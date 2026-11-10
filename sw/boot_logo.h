#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "pico/platform.h"
#include "pico/time.h"
#include "hardware/sync.h"

/* Splash hold: 0 = off, 1..BOOT_LOGO_SEC_MAX seconds (OSD step 1).
 * Default matches the old fixed 5s splash; legacy boot_logo on/1 maps here. */
#define BOOT_LOGO_SEC_MAX      30u
#define BOOT_LOGO_SEC_DEFAULT  5u
#define BOOT_LOGO_MS           (BOOT_LOGO_SEC_DEFAULT * 1000u)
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
/* Decoded PNG is staged in IMAGE_DATA, then kept in a RAM bitmap for composite.
 * Larger pictures are cropped to the top-left of this box.
 * H capped at 32 (was 96): reclaim ~6 KiB BSS so heap fits DVI_N_TMDS_BUFFERS=6
 * after FatFS/stdio (~1.4 KiB) ahead of dvi_init. Splash plate is 96x14. */
#define BOOT_LOGO_PNG_MAX_W   96
#define BOOT_LOGO_PNG_MAX_H   32
#define BOOT_LOGO_TRANSPARENT 0xff

#define PIX6_WHITE            0x3f
#define PIX6_RED              0x30
#define PIX6_GREEN            0x0c
#define PIX6_BLUE             0x03
#define PIX6_LOGO_BG          0x00
#define PIX6_LOGO_BORDER      0x2a

/* Decode logo.png using caller scratch (e.g. IMAGE_DATA). pngle_t + bump at the
 * start; staging pixels at the end. On success, copies the pixels into RAM
 * for the encode path. Width and height stay in RAM with the bitmap. */
bool boot_logo_try_load_png(void *scratch, size_t scratch_bytes);
void boot_logo_init(uint32_t seconds); /* 0 skips splash; else hold seconds (persisted) */
/* Expire splash hold (time_us). Once per frame, from dim line 0. */
void boot_logo_poll_deadline(void);
/* Bitmap is final before DVI starts. Hot path reads these directly.
 * MD does not keep the splash bitmap; the menu uses menu_badge. */
#ifndef CONSOLE_MD
extern uint8_t boot_logo_ram[];
#endif
extern uint8_t boot_logo_w;
extern uint8_t boot_logo_h;

/* Logo row in RAM. NULL if row is past the bitmap. out_w may be NULL. */
static __force_inline const uint8_t *boot_logo_row(uint16_t row, uint16_t *out_w)
{
#ifndef CONSOLE_MD
	if (row >= boot_logo_h) {
		return NULL;
	}
	if (out_w) {
		*out_w = boot_logo_w;
	}
	return boot_logo_ram + (size_t)row * (size_t)boot_logo_w;
#else
	(void)row;
	(void)out_w;
	return NULL;
#endif
}
void boot_logo_composite_scanline(uint8_t *dst, uint16_t vis_y, uint16_t width);

/* Hot encode/OSD path: badge RAM + flags. Callers read these directly. */
extern uint8_t menu_badge[BOOT_LOGO_BADGE_H][BOOT_LOGO_BADGE_W];
extern volatile bool boot_logo_active;
extern volatile bool menu_osd_active;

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

	if (!dst332 || !lut222_to_332) {
		return;
	}
	if (!menu_osd_active) {
		return;
	}
	if (vis_y < STATUS_OSD_Y) {
		return;
	}
	row = (uint16_t)(vis_y - STATUS_OSD_Y);
	if (row >= BOOT_LOGO_BADGE_H) {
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
	uint8_t *out = dst332 + x0 + lo;
	const uint8_t *src = src_row + lo;
	for (uint16_t i = 0; i < n; i++) {
		out[i] = lut222_to_332[src[i] & 63u];
	}
}

/* RGB222 composite into empty_scanline before bright RGB332 LUT (known-good OSD path). */
static __force_inline void status_osd_composite_scanline(uint8_t *dst, uint16_t vis_y, uint16_t width)
{
	const uint8_t *src_row;
	uint16_t badge_h;

	if (!menu_osd_active) {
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
}

/* Persistent single-line settings menu overlay (no auto-expiry). Same blue plate.
 * Live L/R/U/D: status_osd_show_menu() does a partial glyph rewrite when already active.
 * Open: prepare plate+glyphs while inactive, then publish with flag flip + dmb (mirrors hide).
 * status_osd_menu_open_begin() returns true if a rebuild is needed (caller may black-mask);
 * false means warm reopen (badge already matches) - next open_step is flag-only.
 * Publish (menu_osd_active=1) must only run in vertical blank, never mid-active-line.
 * Menu bright path: RGB222 composite into empty_scanline then RGB332 LUT.
 * Dim path stamps the same badge through the full-bright LUTs.
 * Hide: flag only (menu_osd_active=0 + dmb); badge stays warm for reopen. */
void status_osd_show_menu(const char *text);
bool status_osd_menu_open_begin(const char *text); /* true => rebuild pending */
bool status_osd_menu_open_step(void); /* true when published (menu active) */
bool status_osd_menu_open_busy(void);
void status_osd_hide(void);
/* Immediate one-line status on the menu badge (no ^ prefix). Reuses menu_badge
 * RAM; PNG screenshot dump does not need that buffer. Publish is flag+dmb
 * (same composite path as the menu). Safe to call while capture is frozen. */
void status_osd_show_status(const char *text);

