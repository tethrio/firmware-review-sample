/* Host reproduction of the camera receive path in conveyor-counter-stm32f103 (commit 667c0df,
 * Src/main.c). The ring buffer, Cam_readBuffer() and the "count=" parsing are copied with the
 * HAL calls removed. Build with AddressSanitizer to see both overruns:
 *   cc -g -fsanitize=address proofs/camera_parser.c -o camera_parser
 *   ./camera_parser long     -> F1: Cam_readBuffer() writes past camBuf[20]
 *   ./camera_parser short    -> F2: memcpy length underflows for "count=" with no digits
 *   ./camera_parser digits   -> F2: a 12-digit count overruns tempData[10]
 *   ./camera_parser ok       -> a normal frame parses
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char rxBuf1[128];
static uint16_t rxHead1, rxTail1;
static char camBuf[20];

static void Cam_RxInt(char c)
{
	rxBuf1[rxTail1] = c;
	if (++rxTail1 >= 128) {
		rxTail1 = 0;
	}
}

static uint16_t Cam_available(void)
{
	uint8_t tmp = rxTail1;
	return (tmp >= rxHead1) ? (tmp - rxHead1) : (128 - rxHead1 + tmp);
}

static uint16_t Cam_read(uint8_t *buf, uint16_t len)
{
	uint16_t cnt = 0;
	while ((rxHead1 != rxTail1) && (cnt < len)) {
		*buf++ = rxBuf1[rxHead1++];
		if (rxHead1 >= 128) {
			rxHead1 = 0;
		}
		cnt++;
	}
	return cnt;
}

static void Cam_readBuffer(char *CamData)
{
	uint16_t tLen1 = Cam_available();
	if (tLen1) {
		Cam_read((uint8_t *)CamData, tLen1); /* no limit: copies up to 127 bytes */
	}
	memset(rxBuf1, 0, 128);
	rxTail1 = rxHead1 = 0;
}

static void process(void)
{
	char tempData[10];
	memset(camBuf, 0, 20);
	Cam_readBuffer(camBuf);
	char *temp = strstr(camBuf, "count=");
	if (temp != NULL) {
		memset(tempData, 0, 10);
		memcpy(tempData, temp + 6, strlen(camBuf) - 7); /* length taken from camBuf, not temp */
		printf("count %d\n", atoi(tempData));
	}
}

int main(int argc, char **argv)
{
	const char *mode = argc > 1 ? argv[1] : "ok";
	const char *frame = "count=12\r";

	if (!strcmp(mode, "long")) {
		frame = "status=ok;exposure=1200;gain=4;count=12\r"; /* 41 bytes */
	} else if (!strcmp(mode, "digits")) {
		frame = "count=123456789012\r"; /* 19 bytes, copies 12 into tempData[10] */
	} else if (!strcmp(mode, "short")) {
		frame = "count="; /* strlen 6, so 6 - 7 wraps to SIZE_MAX */
	}
	for (const char *p = frame; *p; p++) {
		Cam_RxInt(*p);
	}
	process();
	return 0;
}
