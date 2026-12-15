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

Evidence levels used below: *reproduced on host* means a test in `proofs/` shows the fault in the
isolated receive and parsing path; what then happens on the target (which variables are hit, whether
it keeps running) follows from the source and was not observed. *source* means it follows from the
code and, for F3, the compiled instructions, but was not executed.

## Summary

| # | Finding | Severity | Evidence |
|---|---|---|---|
| F1 | Camera receive copies up to 127 bytes into a 20-byte buffer | High | reproduced on host |
| F2 | `count=` parsing copies the wrong length: underflow on a short frame, overrun on a long number | High | reproduced on host |
| F3 | A zero setting can divide by zero in the settings calculation (start-up and menu save) or on the encoder interrupt's remainder path, depending on which setting is zero: the camera trigger stops, or fires on every pulse | High | source and disassembly |
| F4 | Variables shared with interrupts are not `volatile`, and the receive buffer is reset while the interrupt may be writing | Medium | source |
| F5 | Settings in flash have no integrity check; a power cut during a save can lose the settings or leave a mix of old and partly written values | Medium | source |
| F6 | A UART error stops camera reception until the next reset | Medium | source |
| F7 | No watchdog, and the menu loop blocks camera processing | Low | source |
| F8 | The unused Modbus master trusts the byte count in the reply | Low | source |
| F9 | The EXTI callback ignores which pin fired, and smaller robustness points | Low | source |

Verdict: repair. The counting logic and the hardware interface are sound, and the faults are
concentrated in two places: the camera receive path (F1, F2, F4, F6) and settings storage (F3, F5).
Both areas can be repaired without changing the design. The fixed build should then be checked on
the bench for camera timing and settings saves before it ships. We would not ship new units before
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

Both call sites (start-up and the main loop) pass `camBuf`, which is 20 bytes. Any camera message
longer than 20 bytes, or two messages arriving before the main loop reads them, writes past
`camBuf`. On the target that lands in whatever the linker placed after it; the MPU is not
configured, so nothing stops the write. Which variables are hit, and whether the firmware then
misbehaves visibly, depends on the memory layout and was not observed.

`proofs/camera_parser.c long` feeds a 41-byte frame to the copied receive path; AddressSanitizer
reports a global-buffer-overflow on the first byte past `camBuf`.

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
  this requests a copy of about 4 GB into a 10-byte buffer; what the controller does after that
  is undefined and was not observed.
- A 12-digit count overruns `tempData[10]` on the stack (`proofs/camera_parser.c digits`).

`atoi()` then accepts any garbage without reporting an error. Its behaviour is undefined when the
number does not fit an `int`, and a result that does fit is then stored in a `uint16_t`, so a count
above 65,535 wraps.

**Fix:** parse with `strtoul()` from `temp + 6`, check `endptr` and the range, and drop the copy into
`tempData` entirely.

### F3. Divide-by-zero in the encoder interrupt (High, source and disassembly)

```c
intCount = (camVision * encoderPPR) / dpr;      /* main() */
maxCnt = (0xFFFFFFFF / encoderPPR) * encoderPPR;
...
++enc_cnt;                                      /* extProcessInterrupt(), in the EXTI ISR */
if (enc_cnt >= maxCnt) enc_cnt = 0;
if (enc_cnt % intCount == 0) { /* trigger the camera */ }
```

`dpr`, `camVision` and `encoderPPR` come from the keypad menu or from flash, and none is
range-checked. The editor offers four digits for `encoderPPR` and three for `dpr` and `camVision`,
and every field accepts 0. The digits are kept between edits, so the entry widths do not validate anything, and values read
from flash are used as they are. Two different things can go wrong:

- A `camVision * encoderPPR` smaller than a non-zero `dpr` makes `intCount` 0 by ordinary integer
  truncation, which is defined behaviour; the problem appears later, when the interrupt takes
  `enc_cnt % 0`.
- A `dpr` of 0 (for `intCount`) or an `encoderPPR` of 0 (for `maxCnt`) is a division by zero in the
  settings calculation itself.

Division or remainder by zero is undefined behaviour in C. The same calculations run at start-up
and again whenever the menu saves new settings. What this build does follows from its instructions
(`arm-none-eabi-objdump --disassemble=extProcessInterrupt`): the compiler folds the wrap into a
separate branch that resets the counter and triggers directly, and computes the remainder with
`UDIV` and `MLS`. The firmware does not set `DIV_0_TRP`, so `UDIV` by zero returns 0 instead of
faulting.

- `intCount` zero, `encoderPPR` non-zero: the remainder evaluates to `enc_cnt`, which is never 0
  on that path, so the camera is triggered only when the counter wraps at `maxCnt`
  (4,294,967,000 pulses at the default 500 PPR, and between 4,294,957,674 and 4,294,967,295 for
  any four-digit PPR from 1 to 9,999). In practice the trigger stops and nothing is counted, with no error shown.
- `encoderPPR` zero: `maxCnt` becomes 0, the wrap branch is taken on every pulse, and the camera is
  triggered on every encoder pulse instead of once per compartment.

Either way the count is wrong without any warning. With the trap enabled, a zero `dpr` or
`encoderPPR` would fault in `main()` when `intCount` and `maxCnt` are computed, at start-up or on a
menu save, and a zero
`intCount` with a non-zero `dpr` would fault in the interrupt on the first pulse that takes the
remainder path (every pulse except the wrap).

**Fix:** range-check every setting when it is entered and when it is read from flash, and refuse
values that make `intCount` zero.

### F4. Interrupt-shared state (Medium, source)

`enc_cnt`, `readCam`, `rxHead1` and `rxTail1` are written in interrupt context and read in the main
loop, but none is `volatile`, so the compiler may keep a stale copy in a register at `-Os`.
`Cam_readBuffer()` also clears the ring and resets both indices while the UART interrupt may be
storing the next byte, so a byte that arrives at that moment is lost or lands at a stale index.

**Fix:** declare the shared variables `volatile`; let the interrupt own `rxTail1` and the main loop
own `rxHead1`, and never reset both from the main loop. The ring also cannot tell full from
empty: after 128 unread bytes the tail catches the head and the buffer reads as empty.

The main loop's `enc_cnt = 0` is a single 32-bit store and cannot interrupt the encoder ISR, so
the reset itself is not lost. What is missing is ordering with the rest of the shared state: a
trigger and a `readCam` flag raised just before the reset are still processed after it, and the
menu rewrites `intCount` and `maxCnt` while the interrupt keeps using them. Mask the encoder
interrupt while resetting the count or applying new settings, so the interrupt always sees one
consistent set. For a count reset, also decide what happens to camera data already on its way. Masking the
receive interrupt and clearing `readCam` and the ring is not enough: a response to the last
trigger before the reset can still arrive after the first trigger that follows it, and nothing
in it says which trigger it answers. If the camera protocol carries a request or sequence
number, match each response to its trigger; that is the robust fix. Otherwise quiesce the camera
transaction first: stop issuing triggers and wait until the camera has answered. A response
timeout is enough only if the camera's documentation guarantees no reply can come after it, or
if the camera is actively reset or resynchronised at that point. Then clear the UART (including
its overrun flag) and the parser state, and resume with a fresh trigger. `readCam` is a single flag, so two results that arrive before the main loop runs
collapse into one; count them instead.

### F5. Settings storage (Medium, source)

`Flash_Write()` erases the last 1 KB page and programs four words, ignoring the return codes of
`HAL_FLASHEx_Erase()` and `HAL_FLASH_Program()`. There is no CRC and no version field. At boot, if
any of the four words reads `0xFFFFFFFF` the firmware writes the defaults over all of them.

A power cut during a save (the page erase alone takes 20 to 40 ms on this part) can go two ways.
If any word is still erased, the next boot silently writes the defaults over all four settings. If
the cut happens mid-programming, a word can be left partly written: it is not `0xFFFFFFFF`, so it
passes the check and is used as a setting, with no range check. Either way the operator is not
told. The page at `0x0800FC00` is also not
reserved in the linker script; the image is 17.6 KB today, so it is safe for now, but nothing stops
a future build from growing into it.

**Fix:** store a record with a magic number, a sequence number and a CRC; alternate between two
pages and keep the newer valid record; check every HAL return code; reserve the pages in
`STM32F103C8_FLASH.ld`; show a "settings reset" message if no valid record is found.

### F6. Reception stops after a UART error (Medium, source)

Reception is restarted one byte at a time from `HAL_UART_RxCpltCallback()`. There is no
`HAL_UART_ErrorCallback()`. When the HAL sees an overrun, framing or noise error it aborts the DMA
transfer and calls the error callback instead of the completion callback, so nothing restarts
reception and the controller stops hearing the camera until it is reset. An overrun becomes
possible when the per-byte restart is delayed by more than a character time, for example by a
flash erase; how often that happens depends on the camera's baud rate and timing, which were not
measured.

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
for a reply or a t3.5 gap. The header also defines `Rx_data3`, which only links because the Makefile
passes `-fcommon`, and declares `rxBuf` as `static`, so each file that includes the header gets its
own copy of the receive ring.

**Fix:** if Modbus is needed, replace this file with a master that waits for t3.5, checks address,
function, byte count and CRC, and copies at most the caller's buffer size. The open-source
[rtu2mqtt](https://github.com/tethrio/rtu2mqtt) core has a validated response parser that could be
reused.

### F9. EXTI pin ignored, and smaller points (Low, source)

`HAL_GPIO_EXTI_Callback()` discards the pin that fired and always passes `ENCODER_Pin` to
`extProcessInterrupt()`. Only the encoder line is configured as an interrupt today, so the build
counts correctly, but enabling any other EXTI line would add encoder counts.

Smaller points: the LCD `delay_us()` spins on the DWT cycle counter with no upper bound, so it
would hang if the counter ever stopped; the LCD driver's line offsets are hard-coded for the 20x4
display it is used with.

**Fix:** pass `GPIO_Pin` through and act only on the encoder pin; bound the delay loop.

## What went well

- The encoder interrupt does very little work, and counting does not depend on the main loop.
- Settings survive a reset when the save completes, and blank flash is handled on first boot.
- `snprintf()` with explicit sizes is used for the formatted LCD lines.
- The build is reproducible from the Makefile with the GNU Arm toolchain.

## Reproducing the proofs

```sh
cc -g -fsanitize=address proofs/camera_parser.c -o camera_parser
./camera_parser ok       # count 12
./camera_parser long     # F1: global-buffer-overflow past camBuf
./camera_parser digits   # F2: stack-buffer-overflow in tempData
./camera_parser short    # F2: negative-size memcpy
```

`proofs/camera_parser.c` copies the ring buffer, `Cam_readBuffer()` and the `count=` parsing from
`Src/main.c`, with the DMA callback replaced by direct byte injection. It shows the faults in that
code path; it does not reproduce the target's timing or memory layout.
