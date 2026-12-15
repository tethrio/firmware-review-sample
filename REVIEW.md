# Firmware review: conveyor-counter-stm32f103

Code reviewed: [tethrio/conveyor-counter-stm32f103](https://github.com/tethrio/conveyor-counter-stm32f103)
at commit `667c0df`. This is our own 2019 production firmware, released under MIT. We reviewed it
the way we would review a client's code, so the findings and the format can be read in public.

Target: STM32F103C8 (Cortex-M3, 64 KB flash, 20 KB RAM), STM32Cube HAL, no RTOS. About
1,850 lines of application code in `Src/main.c`, `Src/modbusRTU_485.c`, `Src/lcd_hd44780.c` and
`Src/stm32f1xx_it.c`. The vendor HAL was not reviewed.

Method: read every application source file; trace each external input (camera serial link,
keypad, encoder interrupt, internal flash) to where it is used; build the image with the project
Makefile; reproduce the parsing faults on a host with AddressSanitizer (`proofs/`). Nothing was run
on the original hardware for this review.

Evidence levels used below: *reproduced* means a test in `proofs/` shows the fault;
*source* means it follows from the code but was not executed.

## Summary

| # | Finding | Severity | Evidence |
|---|---|---|---|
| F1 | Camera receive copies up to 127 bytes into a 20-byte buffer | High | reproduced |
| F2 | `count=` parsing copies the wrong length: underflow on a short frame, overrun on a long number | High | reproduced |
| F3 | A zero setting divides by zero in the encoder interrupt, and counting silently stops | High | source |
| F4 | Variables shared with interrupts are not `volatile`, and the receive buffer is reset while the interrupt may be writing | Medium | source |
| F5 | Settings in flash have no integrity check, and a power cut during a save resets every setting to its default | Medium | source |
| F6 | A UART error stops camera reception until the next reset | Medium | source |
| F7 | No watchdog, and the menu loop blocks camera processing | Low | source |
| F8 | The unused Modbus master trusts the byte count in the reply | Low | source |

Verdict: repair. The counting logic and the hardware interface are sound, and the faults are
concentrated in two places: the camera receive path (F1, F2, F4, F6) and settings storage (F3, F5).
Both can be fixed in a few days without changing the design. We would not ship new units before
F1 to F3 are fixed.

## Findings

### F1. Camera receive overruns `camBuf` (High, reproduced)

`Cam_readBuffer()` (`Src/main.c`) copies everything in the 128-byte receive ring into the
caller's buffer:

```c
uint16_t tLen1 = Cam_available();
if (tLen1)
    Cam_read(CamData, tLen1);
```

The only caller passes `camBuf`, which is 20 bytes. Any camera message longer than 20 bytes, or two
messages arriving before the main loop reads them, writes past `camBuf` into the globals that follow
it in RAM. The MPU is not configured, so the
Cortex-M3 does not fault: data is corrupted silently.

`proofs/camera_parser.c long` feeds a 41-byte frame; AddressSanitizer reports a
global-buffer-overflow on the first byte past `camBuf`.

**Fix:** pass the destination size to `Cam_readBuffer()` and copy at most `size - 1` bytes, then
terminate. Better, frame the camera protocol: accumulate bytes until the line terminator, reject
lines longer than the buffer, and count rejected lines.

### F2. `count=` parsing copies the wrong length (High, reproduced)

```c
temp = strstr(camBuf, "count=");
if (temp != NULL) {
    memcpy(tempData, temp + 6, strlen(camBuf) - 7);
```

The length is computed from the start of `camBuf`, not from `temp`, and it is not limited to
`sizeof tempData` (10). It is only right when the frame starts with `count=` and ends with exactly
one terminator byte.

- `count=` with nothing after it gives `strlen(camBuf) - 7` = `SIZE_MAX`
  (`proofs/camera_parser.c short`: AddressSanitizer reports a negative-size memcpy). On the target
  this copies until it faults.
- A 12-digit count overruns `tempData[10]` on the stack (`proofs/camera_parser.c digits`).

`atoi()` then accepts any garbage without reporting an error, and the result is stored in a
`uint16_t`, so a count above 65,535 wraps.

**Fix:** parse with `strtoul()` from `temp + 6`, check `endptr` and the range, and drop the copy into
`tempData` entirely.

### F3. Divide-by-zero stops counting (High, source)

```c
intCount = (camVision * encoderPPR) / dpr;      /* main() */
...
if (enc_cnt % intCount == 0)                    /* extProcessInterrupt(), in the EXTI ISR */
```

`dpr`, `camVision` and `encoderPPR` come from the keypad menu (five digits each, so 0 is
accepted) or from flash, and none is range-checked. A `dpr` of 0, or a `camVision * encoderPPR`
smaller than `dpr`, makes `intCount` zero. An `encoderPPR` of 0 is also a division by zero in
`maxCnt = (0xFFFFFFFF / encoderPPR) * encoderPPR`.

The firmware does not set `DIV_0_TRP` in `SCB->CCR`, so the Cortex-M3 does not fault: unsigned
division by zero returns 0. `enc_cnt % 0` then evaluates to `enc_cnt`, the condition is true only
when the counter is 0, and the camera trigger stops firing. The line keeps running and nothing is
counted, with no error on the display. With the trap enabled, the same setting would fault inside
the interrupt.

**Fix:** range-check every setting when it is entered and when it is read from flash, and refuse
values that make `intCount` zero.

### F4. Interrupt-shared state (Medium, source)

`enc_cnt`, `readCam`, `rxHead1` and `rxTail1` are written in interrupt context and read in the main
loop, but none is `volatile`, so the compiler may keep a stale copy in a register at `-Os`.
`Cam_readBuffer()` also clears the ring and resets both indices while the UART interrupt may be
storing the next byte, so a byte that arrives at that moment is lost or lands at a stale index.

**Fix:** declare the shared variables `volatile`; let the interrupt own `rxTail1` and the main loop
own `rxHead1`, and never reset both from the main loop. For multi-byte reads of `enc_cnt` on this
core a single 32-bit load is atomic, but read-modify-write from the main loop (`enc_cnt = 0` while
the interrupt increments it) needs the interrupt briefly masked.

### F5. Settings storage (Medium, source)

`Flash_Write()` erases the last 1 KB page and programs four words, ignoring the return codes of
`HAL_FLASHEx_Erase()` and `HAL_FLASH_Program()`. There is no CRC and no version field. At boot, if
any of the four words reads `0xFFFFFFFF` the firmware writes the defaults over all of them.

So a power cut between the erase and the last program step (a window of a few tens of milliseconds
every time the operator saves) resets the target count, encoder resolution, travel and compartment
length to factory values without telling the operator. The page at `0x0800FC00` is also not
reserved in the linker script; the image is 17.6 KB today, so it is safe for now, but nothing stops
a future build from growing into it.

**Fix:** store a record with a magic number, a sequence number and a CRC; alternate between two
pages and keep the newer valid record; check every HAL return code; reserve the pages in
`STM32F103C8_FLASH.ld`; show a "settings reset" message if no valid record is found.

### F6. Reception stops after a UART error (Medium, source)

Reception is restarted one byte at a time from `HAL_UART_RxCpltCallback()`. There is no
`HAL_UART_ErrorCallback()`. When the HAL sees an overrun, framing or noise error it aborts the DMA
transfer and calls the error callback instead of the completion callback, so nothing restarts
reception and the controller stops hearing the camera until it is reset. An overrun is likely
whenever an interrupt or a flash erase delays the restart by more than one character time.

**Fix:** add an error callback that clears the error and restarts reception, and count errors. A
circular DMA buffer with the UART idle-line interrupt removes the per-byte restart altogether.

### F7. No watchdog; menu blocks processing (Low, source)

The independent watchdog is not enabled, so a hang (for example after F1 corrupts a pointer) needs a
power cycle. `lcdMenu()` runs its own `while (1)` loop; encoder pulses are still counted by the
interrupt, but camera results are not read while the menu is open, so compartments that pass
during that time are not added to the total.

**Fix:** enable the IWDG and refresh it from the main loop and the menu loop; stop or pause the
line while the menu is open, or keep reading the camera inside the menu loop.

### F8. Modbus master trusts the reply (Low, source)

The Modbus RTU master in `Src/modbusRTU_485.c` is not called in this build, but it would be unsafe to
enable as is: `memcpy(modRcv, &modRes[3], modRes[2])` uses the byte count from the wire without
checking it against the received length or the caller's buffer; the reply's slave address is not
compared with the request; and `readBuffer()` reads immediately after transmitting, without waiting
for a reply or a t3.5 gap. The header also defines variables (`Rx_data3`, `rxBuf`), which only links
because the Makefile passes `-fcommon`.

**Fix:** if Modbus is needed, replace this file with a master that waits for t3.5, checks address,
function, byte count and CRC, and copies at most the caller's buffer size. The open-source
[rtu2mqtt](https://github.com/tethrio/rtu2mqtt) core has a validated response parser that could be
reused.

## What went well

- The encoder interrupt does very little work, and counting does not depend on the main loop.
- Settings survive a reset when the save completes, and blank flash is handled on first boot.
- `snprintf()` with explicit sizes is used for every LCD line.
- The build is reproducible from the Makefile with the GNU Arm toolchain.

## Reproducing the proofs

```sh
cc -g -fsanitize=address proofs/camera_parser.c -o camera_parser
./camera_parser ok       # count 12
./camera_parser long     # F1: global-buffer-overflow past camBuf
./camera_parser digits   # F2: stack-buffer-overflow in tempData
./camera_parser short    # F2: negative-size memcpy
```

`proofs/camera_parser.c` copies the receive and parsing code from `Src/main.c` with the HAL calls
removed, so the behaviour on the host matches the target for these paths.
