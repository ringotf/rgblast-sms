#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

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
void boot_logo_init(void);
bool boot_logo_is_active(void);
void boot_logo_composite_scanline(uint8_t *dst, uint16_t vis_y, uint16_t width);

/* Brief PETSCII badge for scanline mode (mode change + after boot logo). */
#define STATUS_OSD_MS 6000
void status_osd_show(const char *text);
bool status_osd_is_active(void);
void status_osd_composite_scanline(uint8_t *dst, uint16_t vis_y, uint16_t width);

/* Persistent single-line settings menu overlay (no auto-expiry). Same blue plate.
 * Live L/R/U/D: status_osd_show_menu() does a partial glyph rewrite when already active.
 * Open: prepare plate+glyphs while inactive, then publish with flag flip + dmb (mirrors hide).
 * status_osd_menu_open_begin() returns true if a rebuild is needed (caller may black-mask);
 * false means warm reopen (badge already matches) — next open_step is flag-only.
 * Publish (menu_osd_active=1) must only run in vertical blank, never mid-active-line.
 * Menu composite uses opaque chamfer-span memcpy (no per-pixel test on bright path).
 * Hide: flags only (menu_osd_active/status_osd_active=0 + dmb); badge stays warm for reopen. */
void status_osd_show_menu(const char *text);
bool status_osd_menu_open_begin(const char *text); /* true => rebuild pending */
bool status_osd_menu_open_step(void); /* true when published (menu active) */
bool status_osd_menu_open_busy(void);
void status_osd_hide(void);
bool status_osd_menu_is_active(void);
