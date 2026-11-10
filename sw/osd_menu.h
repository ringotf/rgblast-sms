#pragma once

/* OSD settings menu: pad open/nav/apply/close, glyph refresh, underrun black-mask.
 * status_osd_* glyph/composite hot path stays in boot_logo.h (force_inline). */

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MENU_IDX_SCANLINE   0u
#define MENU_IDX_INTENSITY  1u
#ifdef VIDEO_MODE_PAL60
#define MENU_IDX_FRAMERATE  2u
#define MENU_IDX_FLASH_ADC  3u
#define MENU_IDX_BLACK_LIFT 4u
#define MENU_IDX_SYNC_LEVEL 5u
#define MENU_IDX_SYNC_DELAY 6u
#define MENU_IDX_BOOT_LOGO  7u
#define MENU_IDX_FW_VER     8u
#define MENU_IDX_SHOT_6BIT  9u
#define MENU_IDX_SHOT_24BIT 10u
#define MENU_IDX_RESET      11u
#define MENU_ITEM_COUNT     12u
#else
#define MENU_IDX_FLASH_ADC  2u
#define MENU_IDX_BLACK_LIFT 3u
#define MENU_IDX_SYNC_LEVEL 4u
#define MENU_IDX_SYNC_DELAY 5u
#define MENU_IDX_BOOT_LOGO  6u
#define MENU_IDX_FW_VER     7u
#define MENU_IDX_SHOT_6BIT  8u
#define MENU_IDX_SHOT_24BIT 9u
#define MENU_IDX_RESET      10u
#define MENU_ITEM_COUNT     11u
#endif

/* Keep underrun black after a flash save; frame service restores red. */
#define POST_SAVE_BLACK_HOLD_FRAMES 120u

typedef struct {
	bool up;
	bool down;
	bool left;
	bool right;
	bool b1;
	bool b2;
	bool pause;
} osd_menu_pad_t;

const char *scanline_mode_name(uint32_t mode);

void osd_menu_ur_mask_black(uint32_t hold_us);
void osd_menu_ur_mask_black_frames(uint8_t frames);
void osd_menu_ur_mask_settle_after_save(void);
void osd_menu_ur_mask_service(uint32_t now);

/* Per main-loop iter: ACTIVE->blank edge drives LUT rebuild / menu open / glyph refresh. */
void osd_menu_frame_tick(bool dvi_in_active);

/* Paint the first menu row and leave it visible. No pad, no splash. */
void osd_menu_pin_open(void);

/* PAD_SR_APPLY: open chord, navigate, live L/R, close+save. */
void osd_menu_pad_apply(const osd_menu_pad_t *cur,
	bool pause_pressed, bool b1_pressed, bool b2_pressed,
	bool left_pressed, bool right_pressed,
	bool up_pressed, bool down_pressed);

#ifdef __cplusplus
}
#endif
