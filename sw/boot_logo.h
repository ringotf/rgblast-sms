#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "pico/platform.h"
#include "pico/time.h"
#include "hardware/sync.h"

#define BOOT_LOGO_MS          5000
#define BOOT_LOGO_SCALE       1
#define BOOT_LOGO_FONT_W      8
#define BOOT_LOGO_FONT_H      8
#define BOOT_LOGO_ADVANCE     (BOOT_LOGO_FONT_W * BOOT_LOGO_SCALE)
#define BOOT_LOGO_MARGIN_X    4
#define BOOT_LOGO_MARGIN_Y    4
#define BOOT_LOGO_NCHARS      26
#define BOOT_LOGO_PAD_X       4
#define BOOT_LOGO_PAD_Y       3
#define BOOT_LOGO_CHAMFER     2
#define BOOT_LOGO_TEXT_W      (BOOT_LOGO_ADVANCE * BOOT_LOGO_NCHARS)
#define BOOT_LOGO_TEXT_H      (BOOT_LOGO_FONT_H * BOOT_LOGO_SCALE)
#define BOOT_LOGO_BADGE_W     (BOOT_LOGO_TEXT_W + 2 * BOOT_LOGO_PAD_X)
#define BOOT_LOGO_BADGE_H     (BOOT_LOGO_TEXT_H + 2 * BOOT_LOGO_PAD_Y)
/* Status/menu OSD: bottom-aligned in the 240-line SMS frame. */
#define STATUS_OSD_Y         (240 - BOOT_LOGO_BADGE_H)
/* Decoded PNG staging uses IMAGE_DATA scratch; pixels persist in firmware flash. */
#define BOOT_LOGO_PNG_MAX_W   128
#define BOOT_LOGO_PNG_MAX_H   128
#define BOOT_LOGO_TRANSPARENT 0xff

#define PIX6_WHITE            0x3f
#define PIX6_RED              0x30
#define PIX6_GREEN            0x0c
#define PIX6_BLUE             0x03
#define PIX6_LOGO_BG          0x00
#define PIX6_LOGO_BORDER      0x2a

/*
 * Firmware flash map (1 MiB reserve; FatFS @ 0x100000 untouched):
 *   [0, FLASH_LOGO_OFFSET)           UF2 / firmware image (must stay below logo)
 *   [FLASH_LOGO_OFFSET, CONFIG)      boot logo slot (erase-aligned)
 *   [FLASH_CONFIG_OFFSET, 0x100000)  config sector
 *   [0x100000, …)                    FatFS
 *
 * Defaults match main.h; keep identical if both headers define them.
 */
#ifndef FLASH_CONFIG_OFFSET
#define FLASH_CONFIG_OFFSET   (0x100000u - 4096u)
#endif
#ifndef FLASH_LOGO_OFFSET
#define FLASH_LOGO_OFFSET     0xFA000u
#endif
#ifndef FLASH_LOGO_SIZE
/* 0xFA000 .. 0xFF000 = 20 KiB (5×4K); enough for hdr + 128×128. */
#define FLASH_LOGO_SIZE       (FLASH_CONFIG_OFFSET - FLASH_LOGO_OFFSET)
#endif

#define FLASH_LOGO_MAGIC      0x4F474F4Cu /* "LOGO" LE */
#define FLASH_LOGO_VERSION    1u

/* Decode logo.png using caller scratch (e.g. IMAGE_DATA). pngle_t + bump at the
 * start; staging pixels at the end. On success, programs FLASH_LOGO_OFFSET and
 * composites from XIP (no RAM bitmap, no FatFS cache file). */
bool boot_logo_try_load_png(void *scratch, size_t scratch_bytes);
void boot_logo_init(bool enable); /* enable=false skips splash (persisted boot_logo) */
bool boot_logo_is_active(void);
void boot_logo_composite_scanline(uint8_t *dst, uint16_t vis_y, uint16_t width);

/* Brief PETSCII badge for scanline mode (mode change + after boot logo). */
#define STATUS_OSD_MS 6000
void status_osd_show(const char *text);

/* Hot encode/OSD path: badge RAM + flags visible so stamp/composite/is_active
 * can be __force_inline into dvi bright encode (no call / no XIP). */
extern uint8_t status_badge[BOOT_LOGO_BADGE_H][BOOT_LOGO_BADGE_W];
extern uint8_t menu_badge[BOOT_LOGO_BADGE_H][BOOT_LOGO_BADGE_W];
extern volatile bool status_osd_active;
extern volatile bool menu_osd_active;
extern uint32_t status_osd_deadline_us;

static __force_inline bool status_osd_is_active(void)
{
	return status_osd_active || menu_osd_active;
}

static __force_inline bool status_osd_menu_is_active(void)
{
	return menu_osd_active;
}

/* Chamfer inset for row y: opaque span [lo, BOOT_LOGO_BADGE_W - lo). */
static __force_inline uint16_t menu_osd_chamfer_lo(uint16_t row)
{
	const int c = BOOT_LOGO_CHAMFER;
	const int h = BOOT_LOGO_BADGE_H;
	int y = (int)row;
	int a = c - y;
	int b = c - (h - 1 - y);
	int lo = 0;
	if (a > lo) lo = a;
	if (b > lo) lo = b;
	if (lo < 0) lo = 0;
	return (uint16_t)lo;
}

/* Unused alternate: post-LUT RGB332 stamp (caused OSD-row underruns / red).
 * Kept for reference; bright path uses status_osd_composite_scanline instead. */
static __force_inline void status_osd_stamp_rgb332(uint8_t *dst332, uint16_t vis_y, uint16_t width,
                                                   const uint8_t lut222_to_332[64])
{
	const uint8_t *src_row;
	uint16_t row;
	bool menu;

	if (!dst332 || !lut222_to_332) {
		return;
	}
	if (menu_osd_active) {
		if (vis_y < STATUS_OSD_Y) {
			return;
		}
		row = (uint16_t)(vis_y - STATUS_OSD_Y);
		if (row >= BOOT_LOGO_BADGE_H) {
			return;
		}
		src_row = menu_badge[row];
		menu = true;
	} else if (status_osd_active) {
		__dmb();
		uint32_t until = status_osd_deadline_us;
		if ((int32_t)(time_us_32() - until) >= 0) {
			status_osd_active = false;
			__dmb();
			return;
		}
		if (vis_y < STATUS_OSD_Y) {
			return;
		}
		row = (uint16_t)(vis_y - STATUS_OSD_Y);
		if (row >= BOOT_LOGO_BADGE_H) {
			return;
		}
		src_row = status_badge[row];
		menu = false;
	} else {
		return;
	}

	const uint16_t x0 = BOOT_LOGO_MARGIN_X;
	if (x0 >= width) {
		return;
	}

	if (menu) {
		uint16_t lo = menu_osd_chamfer_lo(row);
		uint16_t hi = (uint16_t)(BOOT_LOGO_BADGE_W - lo);
		if (hi <= lo) {
			return;
		}
		uint16_t n = (uint16_t)(hi - lo);
		if ((uint32_t)x0 + lo + n > width) {
			if ((uint32_t)x0 + lo >= width) {
				return;
			}
			n = (uint16_t)(width - x0 - lo);
		}
		uint8_t *out = dst332 + x0 + lo;
		const uint8_t *src = src_row + lo;
		for (uint16_t i = 0; i < n; i++) {
			out[i] = lut222_to_332[src[i] & 63u];
		}
	} else {
		uint16_t n = BOOT_LOGO_BADGE_W;
		if ((uint32_t)x0 + n > width) {
			n = (uint16_t)(width - x0);
		}
		uint8_t *out = dst332 + x0;
		for (uint16_t x = 0; x < n; x++) {
			uint8_t p = src_row[x];
			if (p != BOOT_LOGO_TRANSPARENT) {
				out[x] = lut222_to_332[p & 63u];
			}
		}
	}
}

/* RGB222 composite into empty_scanline before bright RGB332 LUT (known-good OSD path). */
static __force_inline void status_osd_composite_scanline(uint8_t *dst, uint16_t vis_y, uint16_t width)
{
	const uint8_t *src_row;
	uint16_t badge_h;

	if (menu_osd_active) {
		badge_h = BOOT_LOGO_BADGE_H;
		if (vis_y < STATUS_OSD_Y) {
			return;
		}
		uint16_t row = (uint16_t)(vis_y - STATUS_OSD_Y);
		if (row >= badge_h) {
			return;
		}
		src_row = menu_badge[row];
		const uint16_t x0 = BOOT_LOGO_MARGIN_X;
		if (x0 >= width) {
			return;
		}
		uint16_t lo = menu_osd_chamfer_lo(row);
		uint16_t hi = (uint16_t)(BOOT_LOGO_BADGE_W - lo);
		if (hi <= lo) {
			return;
		}
		uint16_t n = (uint16_t)(hi - lo);
		if ((uint32_t)x0 + lo + n > width) {
			if ((uint32_t)x0 + lo >= width) {
				return;
			}
			n = (uint16_t)(width - x0 - lo);
		}
		/* memcpy may not inline; word copy for opaque span. */
		uint8_t *out = dst + x0 + lo;
		const uint8_t *src = src_row + lo;
		for (uint16_t i = 0; i < n; i++) {
			out[i] = src[i];
		}
		return;
	} else if (status_osd_active) {
		__dmb();
		uint32_t until = status_osd_deadline_us;
		if ((int32_t)(time_us_32() - until) >= 0) {
			status_osd_active = false;
			__dmb();
			return;
		}
		badge_h = BOOT_LOGO_BADGE_H;
		if (vis_y < STATUS_OSD_Y) {
			return;
		}
		uint16_t row = (uint16_t)(vis_y - STATUS_OSD_Y);
		if (row >= badge_h) {
			return;
		}
		src_row = status_badge[row];
	} else {
		return;
	}

	const uint16_t x0 = BOOT_LOGO_MARGIN_X;
	uint16_t n = BOOT_LOGO_BADGE_W;
	if ((uint32_t)x0 + n > width) {
		n = (width > x0) ? (uint16_t)(width - x0) : 0;
	}
	uint8_t *out = dst + x0;
	for (uint16_t x = 0; x < n; x++) {
		uint8_t p = src_row[x];
		if (p != BOOT_LOGO_TRANSPARENT) {
			out[x] = p;
		}
	}
}

/* Persistent single-line settings menu overlay (no auto-expiry). Same blue plate.
 * Live L/R/U/D: status_osd_show_menu() does a partial glyph rewrite when already active.
 * Open: prepare plate+glyphs while inactive, then publish with flag flip + dmb (mirrors hide).
 * status_osd_menu_open_begin() returns true if a rebuild is needed (caller may black-mask);
 * false means warm reopen (badge already matches) - next open_step is flag-only.
 * Publish (menu_osd_active=1) must only run in vertical blank, never mid-active-line.
 * Menu bright path: RGB222 composite into empty_scanline then RGB332 LUT (bright-only).
 * Hide: flags only (menu_osd_active/status_osd_active=0 + dmb); badge stays warm for reopen. */
void status_osd_show_menu(const char *text);
bool status_osd_menu_open_begin(const char *text); /* true => rebuild pending */
bool status_osd_menu_open_step(void); /* true when published (menu active) */
bool status_osd_menu_open_busy(void);
void status_osd_hide(void);

