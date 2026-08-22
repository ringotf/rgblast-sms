/*
 * CDC packed-FB dump for host Python client (see tools/sms_viewer.py).
 *
 * Request/response only (push stream retired — tear-prone under continuous TX):
 *   host sends '\\n' / '\\r' / 'F' → one RGB6 frame
 *
 * Snapshot under fb_hold → snap[] → release hold → USB TX from snap.
 * Uses tud_ready() (not DTR) so link works with typical serial hosts.
 */
#include <stdio.h>
#include <string.h>

#include "pico/time.h"
#include "hardware/dma.h"
#include "hardware/sync.h"
#include "tusb.h"
#include "main.h"
#include "fb_dump.h"

extern uint32_t IMAGE_DATA[];
extern int dma_chan_capture;
extern int dma_chan_map_in;

volatile bool fb_hold;

#define FB_DUMP_MAGIC  0x36424752u /* 'RGB6' LE */

#ifndef FB_DUMP_CROP_L
#define FB_DUMP_CROP_L  35u
#endif
#ifndef FB_DUMP_CROP_R
#define FB_DUMP_CROP_R  27u
#endif
#ifndef FB_DUMP_CROP_T
#define FB_DUMP_CROP_T  25u
#endif
#ifndef FB_DUMP_CROP_B
#define FB_DUMP_CROP_B  23u
#endif

#define FB_DUMP_SNAP_MAX  61440u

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

static uint8_t fb_dump_snap[FB_DUMP_SNAP_MAX] __attribute__((aligned(4)));

static bool cdc_link_ok(void)
{
	/* Match stdio WITHOUT_DTR: do not require host DTR. */
	return tud_ready();
}

static bool cdc_write_all(const void *data, size_t len)
{
	const uint8_t *p = (const uint8_t *)data;
	size_t off = 0;
	uint32_t idle_spins = 0;

	while (off < len) {
		tud_task();
		if (!cdc_link_ok()) {
			return false;
		}
		uint32_t avail = tud_cdc_write_available();
		if (avail == 0) {
			tud_cdc_write_flush();
			tud_task();
			if (++idle_spins > 50000u) {
				return false;
			}
			continue;
		}
		idle_spins = 0;
		size_t n = len - off;
		if (n > avail) {
			n = avail;
		}
		uint32_t wrote = tud_cdc_write(p + off, (uint32_t)n);
		off += wrote;
	}
	tud_cdc_write_flush();
	tud_task();
	return true;
}

static bool dma_capture_busy(void)
{
	return dma_channel_is_busy(dma_chan_capture) ||
	       dma_channel_is_busy(dma_chan_map_in);
}

static bool wait_capture_idle(uint32_t timeout_ms)
{
	uint32_t t0 = (uint32_t)to_ms_since_boot(get_absolute_time());
	while (dma_capture_busy()) {
		tud_task();
		if ((uint32_t)to_ms_since_boot(get_absolute_time()) - t0 > timeout_ms) {
			return false;
		}
	}
	return true;
}

/*
 * Tear-free crop for request/response (~10 fps class).
 * Wait idle → hold → wait race → memcpy → release. Never abort mid-field.
 */
static bool fb_dump_snapshot_crop(uint16_t height, uint16_t y_skip, uint32_t x_word0,
				  uint32_t dump_words_per_line,
				  uint32_t fb_words_per_line)
{
	if (!wait_capture_idle(50u)) {
		return false;
	}

	fb_hold = true;
	__dmb();

	if (!wait_capture_idle(50u)) {
		fb_hold = false;
		__dmb();
		return false;
	}

	const uint32_t base_word =
		((uint32_t)y_skip * (uint32_t)pixels_in_scanline) / 5u + x_word0;
	uint8_t *dst = fb_dump_snap;
	for (uint16_t row = 0; row < height; row++) {
		const uint32_t *row_words =
			&IMAGE_DATA[base_word + (uint32_t)row * fb_words_per_line];
		memcpy(dst, row_words, dump_words_per_line * 4u);
		dst += dump_words_per_line * 4u;
	}

	__dmb();
	fb_hold = false;
	return true;
}

static void fb_dump_send_frame(void)
{
	const uint32_t fb_stride_px = (uint32_t)pixels_in_scanline;
	const uint32_t fb_words_per_line = fb_stride_px / 5u;

	const uint32_t active_w = (uint32_t)sms_pixel_width;
	const uint32_t active_h = (uint32_t)sms_pixel_height;

	if (FB_DUMP_CROP_L + FB_DUMP_CROP_R >= active_w ||
	    FB_DUMP_CROP_T + FB_DUMP_CROP_B >= active_h) {
		fb_dumps_fail++;
		return;
	}
	if ((FB_DUMP_CROP_L % 5u) != 0u || (fb_stride_px % 5u) != 0u) {
		fb_dumps_fail++;
		return;
	}

	const uint16_t width = (uint16_t)(active_w - FB_DUMP_CROP_L - FB_DUMP_CROP_R);
	const uint16_t height = (uint16_t)(active_h - FB_DUMP_CROP_T - FB_DUMP_CROP_B);
	const uint16_t stride = (uint16_t)(((uint32_t)width + 4u) / 5u * 5u);
	const uint32_t dump_words_per_line = (uint32_t)stride / 5u;
	const uint32_t payload_len = (uint32_t)height * dump_words_per_line * 4u;

	const uint16_t y_skip = (uint16_t)((uint32_t)sms_v_lines_to_skip + FB_DUMP_CROP_T);
	const uint32_t x_word0 = FB_DUMP_CROP_L / 5u;

	if (x_word0 + dump_words_per_line > fb_words_per_line ||
	    payload_len > FB_DUMP_SNAP_MAX) {
		fb_dumps_fail++;
		return;
	}

	if (!fb_dump_snapshot_crop(height, y_skip, x_word0,
				   dump_words_per_line, fb_words_per_line)) {
		fb_dumps_fail++;
		return;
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

	if (!cdc_write_all(&hdr, sizeof(hdr)) ||
	    !cdc_write_all(fb_dump_snap, payload_len)) {
		fb_dumps_fail++;
		return;
	}

	fb_dumps_ok++;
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

	if (!cdc_link_ok()) {
		fb_hold = false;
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
