/*
 * CDC packed-FB dump for host Python client (see tools/sms_viewer.py).
 *
 * Host sends a single request byte: '\\n', '\\r', or 'F'.
 * Device replies with a fixed header + packed 6bpp active-area payload.
 *
 * Wire format (little-endian):
 *   magic        u32  'RGB6' (0x36424752)
 *   width        u16  pixels (320)
 *   height       u16  lines  (240)
 *   stride       u16  pixels per FB line (pixels_in_scanline)
 *   y_skip       u16  lines skipped in FB before active area
 *   bpp          u16  6
 *   pack         u16  5  (pixels per uint32 word)
 *   payload_len  u32  height * (stride/5) * 4
 *   payload      u8[] little-endian uint32 words, row-major active lines only
 *
 * Packing (matches capture map SM / DVI):
 *   word bits [29:24]=pix0 … [5:0]=pix4; each pix = (R2<<4)|(G2<<2)|B2
 *
 * Continuous "push" mode was tried and rolled back — host desync / broken image
 * when binary frames mixed with other CDC traffic. Request/response is reliable.
 */
#include <stdio.h>
#include <string.h>

#include "pico/time.h"
#include "hardware/dma.h"
#include "tusb.h"
#include "main.h"
#include "fb_dump.h"

extern uint32_t IMAGE_DATA[];
extern int dma_chan_capture;

volatile bool fb_hold;

#define FB_DUMP_MAGIC  0x36424752u /* 'RGB6' LE */

typedef struct __attribute__((packed)) {
	uint32_t magic;
	uint16_t width;
	uint16_t height;
	uint16_t stride;
	uint16_t y_skip;
	uint16_t bpp;
	uint16_t pack;
	uint32_t payload_len;
} fb_dump_hdr_t;

_Static_assert(sizeof(fb_dump_hdr_t) == 20, "fb_dump header size");

static uint32_t fb_dumps_ok;
static uint32_t fb_dumps_fail;

static void cdc_write_all(const void *data, size_t len)
{
	const uint8_t *p = (const uint8_t *)data;
	size_t off = 0;
	while (off < len) {
		if (!tud_cdc_connected()) {
			return;
		}
		uint32_t avail = tud_cdc_write_available();
		if (avail == 0) {
			tud_task();
			tud_cdc_write_flush();
			continue;
		}
		size_t n = len - off;
		if (n > avail) {
			n = avail;
		}
		uint32_t wrote = tud_cdc_write(p + off, (uint32_t)n);
		off += wrote;
		if (wrote == 0) {
			tud_task();
		}
	}
	tud_cdc_write_flush();
	tud_task();
}

static void fb_dump_send_frame(void)
{
	const uint16_t width = (uint16_t)sms_pixel_width;
	const uint16_t height = (uint16_t)sms_pixel_height;
	const uint16_t stride = (uint16_t)pixels_in_scanline;
	const uint16_t y_skip = (uint16_t)sms_v_lines_to_skip;
	const uint32_t words_per_line = (uint32_t)stride / 5u;
	const uint32_t payload_len = (uint32_t)height * words_per_line * 4u;

	if ((stride % 5u) != 0) {
		fb_dumps_fail++;
		return;
	}

	fb_hold = true;

	uint32_t wait_start = (uint32_t)to_ms_since_boot(get_absolute_time());
	while (dma_channel_is_busy(dma_chan_capture)) {
		tud_task();
		if ((uint32_t)to_ms_since_boot(get_absolute_time()) - wait_start > 50u) {
			break;
		}
	}

	fb_dump_hdr_t hdr = {
		.magic = FB_DUMP_MAGIC,
		.width = width,
		.height = height,
		.stride = stride,
		.y_skip = y_skip,
		.bpp = 6,
		.pack = 5,
		.payload_len = payload_len,
	};

	cdc_write_all(&hdr, sizeof(hdr));

	const uint32_t base_word = ((uint32_t)y_skip * (uint32_t)stride) / 5u;
	for (uint16_t row = 0; row < height; row++) {
		const uint32_t *row_words = &IMAGE_DATA[base_word + (uint32_t)row * words_per_line];
		cdc_write_all(row_words, words_per_line * 4u);
		if ((row & 7u) == 0u) {
			tud_task();
		}
	}

	fb_hold = false;
	fb_dumps_ok++;
	// Quiet by default — printf mid-CDC can confuse binary clients if they
	// still have data pending. Uncomment for debug:
	// printf("FB dump ok=%lu fail=%lu\n", (unsigned long)fb_dumps_ok, (unsigned long)fb_dumps_fail);
}

void fb_dump_init(void)
{
	fb_hold = false;
	fb_dumps_ok = 0;
	fb_dumps_fail = 0;
}

void fb_dump_task(void)
{
	tud_task();

	if (!tud_cdc_connected()) {
		return;
	}

	while (tud_cdc_available()) {
		int32_t c = tud_cdc_read_char();
		if (c < 0) {
			break;
		}
		if (c == '\n' || c == '\r' || c == 'F' || c == 'f') {
			fb_dump_send_frame();
		}
	}
}
