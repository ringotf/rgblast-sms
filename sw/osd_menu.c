/* OSD settings menu (pad + glyph refresh + underrun mask).
 * Extracted from main.c; behaviour unchanged. SMS DVI stays in dvi_sms.*. */

#include <stdio.h>
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#include "pico/stdlib.h"
#include "hardware/sync.h"

#include "libdvi/dvi.h"
#include "libdvi/dvi_timing.h"
#include "dvi_sms.h"
#include "main.h"
#include "boot_logo.h"
#include "osd_menu.h"
#include "screenshot.h"

/* Glue provided by main.c */
extern struct dvi_inst dvi0;
extern volatile bool scanline_cfg_dirty;
extern uint32_t scanline_cfg_dirty_at;

uint32_t clamp_intensity_pct(uint32_t v);
int32_t clamp_mv_adj(int32_t v);
uint32_t clamp_sync_level_pct(uint32_t v);
void config_apply_defaults(void);
bool save_config(void);
void apply_video_rate(bool ntsc, bool mark_dirty);
void reapply_flash_adc_from_config(void);
void reapply_csync_from_config(void);
void apply_sync_delay_from_config(void);
uint32_t clamp_sync_delay(uint32_t v);

/* Menu cycle indices match scanline_mode_t: Off, Solid, Dim, Luma.
 * Blend (SCANLINE_BLEND) stays in the encode path but is not offered here. */
static const uint8_t scanline_menu_modes[] = {
	(uint8_t)SCANLINE_OFF,
	(uint8_t)SCANLINE_SOLID,
	(uint8_t)SCANLINE_RGB565_DIM,
	(uint8_t)SCANLINE_RGB565_LUMA,
};
#define SCANLINE_MENU_MODE_COUNT (sizeof(scanline_menu_modes) / sizeof(scanline_menu_modes[0]))

static uint32_t scanline_menu_index(uint32_t mode)
{
	for (uint i = 0; i < SCANLINE_MENU_MODE_COUNT; i++) {
		if (scanline_menu_modes[i] == mode) {
			return i;
		}
	}
	return 0u; /* unknown / Blend -> Off in menu cycle */
}

static uint32_t scanline_cycle_mode(uint32_t mode, int dir)
{
	uint32_t idx = scanline_menu_index(mode);
	int n = (int)SCANLINE_MENU_MODE_COUNT;
	int next = ((int)idx + dir) % n;
	if (next < 0) {
		next += n;
	}
	return scanline_menu_modes[next];
}

const char *scanline_mode_name(uint32_t mode)
{
    switch (mode) {
    case SCANLINE_SOLID: return "Solid";
    case SCANLINE_RGB565_DIM: return "Dim";
    case SCANLINE_RGB565_LUMA: return "Luma";
    case SCANLINE_BLEND: return "Blend";
    default: return "Off";
    }
}

static void scanline_badge_text(uint32_t mode, char *buf, size_t buf_len)
{
    snprintf(buf, buf_len, "Scanline: < %s >", scanline_mode_name(mode));
}

static void show_scanline_badge(uint32_t mode)
{
    char text[BOOT_LOGO_NCHARS + 1];
    scanline_badge_text(mode, text, sizeof(text));
    status_osd_show_menu(text);
}
static void format_mv_adj(int32_t v, char *buf, size_t buflen)
{
	/* Always show sign: +0mV / +20mV / -10mV */
	if (v >= 0) {
		snprintf(buf, buflen, "+%ldmV", (long)v);
	} else {
		snprintf(buf, buflen, "-%ldmV", (long)(-v));
	}
}

static void format_menu_item(uint32_t item, uint32_t scanline, uint32_t intensity,
                             bool ntsc, char *text, size_t text_len)
{
	char mvbuf[12];
	if (item == MENU_IDX_INTENSITY) {
		snprintf(text, text_len, "Intensity: < %lu%% >", (unsigned long)intensity);
	}
#ifdef VIDEO_MODE_PAL60
	else if (item == MENU_IDX_FRAMERATE) {
		snprintf(text, text_len, "Framerate: < %s >", ntsc ? "60Hz" : "50Hz");
	}
#endif
	else if (item == MENU_IDX_FLASH_ADC) {
		format_mv_adj(current_config.flash_adc_step_mv, mvbuf, sizeof(mvbuf));
		snprintf(text, text_len, "ADC Step: < %s >", mvbuf);
	} else if (item == MENU_IDX_BLACK_LIFT) {
		format_mv_adj(current_config.black_ref_lift_mv, mvbuf, sizeof(mvbuf));
		snprintf(text, text_len, "Black Lift: < %s >", mvbuf);
	} else if (item == MENU_IDX_SYNC_LEVEL) {
		snprintf(text, text_len, "Sync Level: < %u%% >",
			(unsigned)current_config.sync_level_pct);
	} else if (item == MENU_IDX_SYNC_DELAY) {
		snprintf(text, text_len, "Sync Delay: < %u >",
			(unsigned)current_config.sync_delay);
	} else if (item == MENU_IDX_BOOT_LOGO) {
		if (current_config.boot_logo_sec == 0u) {
			snprintf(text, text_len, "Boot Logo: < Off >");
		} else {
			snprintf(text, text_len, "Boot Logo: < %lus >",
				(unsigned long)current_config.boot_logo_sec);
		}
	} else if (item == MENU_IDX_FW_VER) {
		snprintf(text, text_len, "%s", RGBLAST_SMS_FW_VER_OSD);
	} else if (item == MENU_IDX_SHOT_6BIT) {
		snprintf(text, text_len, "Screenshot 6-bit");
	} else if (item == MENU_IDX_SHOT_24BIT) {
		snprintf(text, text_len, "Screenshot 24-bit");
	} else if (item == MENU_IDX_RESET) {
		snprintf(text, text_len, "Reset To Default");
	} else {
		snprintf(text, text_len, "Scanline: < %s >", scanline_mode_name(scanline));
	}
}

/* Last formatted menu body (no ^ prefix) - skip Up/Down OSD work if unchanged. */
static char menu_osd_body_last[BOOT_LOGO_NCHARS + 1];

static bool menu_osd_body_eq(const char *text)
{
    const char *a = text ? text : "";
    const char *b = menu_osd_body_last;
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

static void menu_osd_body_store(const char *text)
{
    size_t i = 0;
    if (!text) {
        menu_osd_body_last[0] = 0;
        return;
    }
    for (; text[i] && i < BOOT_LOGO_NCHARS; i++) {
        menu_osd_body_last[i] = text[i];
    }
    menu_osd_body_last[i] = 0;
}

static void show_menu_item(uint32_t item, uint32_t scanline, uint32_t intensity, bool ntsc)
{
    char text[BOOT_LOGO_NCHARS + 1];
    format_menu_item(item, scanline, intensity, ntsc, text, sizeof(text));
    /* Skip unchanged: avoids glyph rewrite starving encode when L/R lands on same label. */
    if (menu_osd_body_eq(text)) {
        return;
    }
    menu_osd_body_store(text);
    status_osd_show_menu(text);
}

static void menu_arm_pinned(void);

void osd_menu_pin_open(void)
{
	char text[BOOT_LOGO_NCHARS + 1];
	format_menu_item(MENU_IDX_SCANLINE, current_config.scanlines,
		current_config.intensity, current_config.ntsc_pal_toggle != 0,
		text, sizeof(text));
	status_osd_menu_open_begin(text);
	/* Prepare, then publish. Safe before the scanout loop starts. */
	status_osd_menu_open_step();
	status_osd_menu_open_step();
	/* Visible already. Arm navigation without the Pause+B1+B2 chord. */
	menu_arm_pinned();
}

/* First open: stash text; quiet/vblank tick runs status_osd_menu_open_step().
 * Returns true if badge rebuild is needed (caller may black-mask underrun). */
static bool begin_menu_item(uint32_t item, uint32_t scanline, uint32_t intensity, bool ntsc)
{
    char text[BOOT_LOGO_NCHARS + 1];
    format_menu_item(item, scanline, intensity, ntsc, text, sizeof(text));
    menu_osd_body_store(text);
    return status_osd_menu_open_begin(text);
}

/* Set by live L/R intensity or scanline-mode change; Dim/Luma LUT on next vblank. */
static bool intensity_lut_rebuild_pending = false;

static void apply_scanline_mode(uint32_t mode, bool refresh_menu, bool mark_dirty)
{
    if (mode > (uint32_t)SCANLINE_MENU_MODE_MAX) {
        mode = (uint32_t)SCANLINE_OFF;
    }
    /* Hot path (menu L/R): mode word only - no sync LUT rebuild, no OSD glyphs.
     * Dim/Luma table refresh joins intensity_lut_rebuild_pending on vblank. */
    current_config.scanlines = mode;
    dvi_set_scanline_live(&dvi0, current_config.scanlines);
    if (mode == (uint32_t)SCANLINE_RGB565_DIM
        || mode == (uint32_t)SCANLINE_RGB565_LUMA
        || mode == (uint32_t)SCANLINE_BLEND) {
        intensity_lut_rebuild_pending = true;
    }
    if (mark_dirty) {
        scanline_cfg_dirty = true;
        scanline_cfg_dirty_at = time_us_32();
        printf("%s: scanlines %s\n", __func__, scanline_mode_name(current_config.scanlines));
    }
    if (refresh_menu && status_osd_menu_is_active()) {
        show_scanline_badge(current_config.scanlines);
    }
}


static void apply_scanline_intensity(uint32_t pct, bool refresh_menu, bool mark_dirty)
{
    pct = clamp_intensity_pct(pct);
    current_config.intensity = pct;
    /* Hot path: Solid flat only. Full Dim/Luma LUT rebuild deferred to vblank
     * (same class as scanline L/R - avoid starving encode on APPLY tick). */
    dvi_set_scanline_intensity_live((uint)pct);
    /* Always defer Dim/Luma LUT rebuild to vblank (pre skip-if-current behaviour). */
    intensity_lut_rebuild_pending = true;
    if (mark_dirty) {
        scanline_cfg_dirty = true;
        scanline_cfg_dirty_at = time_us_32();
        printf("%s: intensity %lu%%\n", __func__, (unsigned long)pct);
    }
    (void)refresh_menu;
}


/* One-shot: restore all config defaults and apply live (scanline/PWM/rate). */
static void reset_all_settings_to_defaults(void)
{
	config_apply_defaults();
	apply_scanline_mode(current_config.scanlines, false, false);
	apply_scanline_intensity(current_config.intensity, false, false);
#ifdef VIDEO_MODE_PAL60
	apply_video_rate(!!current_config.ntsc_pal_toggle, false);
#endif
	reapply_flash_adc_from_config();
	reapply_csync_from_config();
	apply_sync_delay_from_config();
}

/* Hold solid underrun colour across OSD open/close spikes (mask red flicker).
 * Time deadline and/or post-publish vblank frame count; either keeps black.
 * Restore red when both expire. */
static uint32_t osd_ur_mask_until;
static uint8_t osd_ur_mask_frames; /* keep black this many further vblanks */
static bool osd_ur_mask_saw_active; /* edge-detect ACTIVE -> blank for frame tick */

void osd_menu_ur_mask_black(uint32_t hold_us)
{
	dvi_set_underrun_rgb(0, 0, 0);
	osd_ur_mask_frames = 0; /* time hold takes over from frame hold */
	osd_ur_mask_until = time_us_32() + hold_us;
}

/* After publish: keep black for N full frames, then restore red. */
void osd_menu_ur_mask_black_frames(uint8_t frames)
{
	dvi_set_underrun_rgb(0, 0, 0);
	osd_ur_mask_frames = frames;
	/* Time backup (~20 ms/frame + slack) if frame edge is missed. */
	osd_ur_mask_until = time_us_32() + (uint32_t)frames * 20000u + 40000u;
}

/* Post-flash settle: do NOT flush intensity LUTs or clear late_scanline_ctr here.
 * Mid-frame LUT rebuild + zeroing late_scanline_ctr while DVI runs desyncs HDMI
 * (late buffers get displayed at the wrong v position instead of being discarded).
 * Leave LUT rebuild pending for the ACTIVE->blank path; keep black until the IRQ
 * drains late_scanline_ctr naturally and the frame hold expires. */
void osd_menu_ur_mask_settle_after_save(void)
{
	/* Intentionally empty of counter/LUT side effects. Caller arms black hold. */
	dvi_set_underrun_rgb(0, 0, 0);
}

void osd_menu_ur_mask_service(uint32_t now)
{
	if (osd_ur_mask_frames) {
		return; /* frame path owns restore */
	}
	if (!osd_ur_mask_until) {
		return;
	}
	if ((int32_t)(now - osd_ur_mask_until) < 0) {
		return;
	}
	osd_ur_mask_until = 0;
	dvi_set_underrun_rgb(1, 0, 0);
}

/* Once per vertical blank: decrement post-publish frame hold. */
static void osd_ur_mask_vblank_frame_tick(void)
{
	if (!osd_ur_mask_frames) {
		return;
	}
	/* Do not count down / restore red while a deferred LUT rebuild is outstanding
	 * or while DMA IRQ is still discarding late TMDS buffers (queue not healthy). */
	if (intensity_lut_rebuild_pending) {
		return;
	}
	if (dvi0.late_scanline_ctr != 0) {
		return;
	}
	if (--osd_ur_mask_frames == 0) {
		osd_ur_mask_until = 0;
		dvi_set_underrun_rgb(1, 0, 0);
	}
}

/* Persist config.txt while DVI runs: black underrun, save, settle, dirty flags.
 * Same path used by dirty close and Reset To Default (menu may stay open). */
static void menu_persist_config(void)
{
	osd_ur_mask_until = 0; /* cancel black-mask restore; we own colour */
	osd_ur_mask_frames = 0;
	/* Black first - before hide or flash - so any spike is black not red. */
	dvi_set_underrun_rgb(0, 0, 0);
	__dmb();
	bool ok = save_config();
	/* Arm black hold; LUT flush stays deferred to vblank; late_scanline_ctr drains in IRQ. */
	osd_menu_ur_mask_settle_after_save();
	osd_menu_ur_mask_black_frames(POST_SAVE_BLACK_HOLD_FRAMES);
	if (ok) {
		scanline_cfg_dirty = false;
	} else {
		scanline_cfg_dirty = true;
		scanline_cfg_dirty_at = time_us_32();
	}
}

/* Dirty close: black FIRST (before hide/flash), flag-only hide, save, restore red. */
static void menu_close_dirty_save(void)
{
	/* Black first - before hide or flash - so any spike is black not red. */
	osd_ur_mask_until = 0;
	osd_ur_mask_frames = 0;
	dvi_set_underrun_rgb(0, 0, 0);
	__dmb();
	status_osd_hide(); /* flags + dmb only */
	menu_persist_config();
}

/* Menu UI state (was function-static in main). */
static bool menu_open = false;
static bool menu_wait_release = false;
static uint32_t menu_baseline_scanline = 0;
static uint32_t menu_pending_scanline = 0;
static uint32_t menu_baseline_intensity = 50;
static uint32_t menu_pending_intensity = 50;
static bool menu_baseline_ntsc = false;
static bool menu_pending_ntsc = false;
static int32_t menu_baseline_flash_adc = 0;
static int32_t menu_baseline_black_lift = 0;
static uint32_t menu_baseline_sync_pct = 30;
static uint32_t menu_baseline_sync_delay = 12;
static uint32_t menu_baseline_boot_logo = 1;
static uint32_t menu_item = 0;
/* Defer status_osd_show_menu off the L/R apply tick so mode int can
 * update immediately. show_menu is partial (text cells only) when the
 * plate is already up. First open: begin now, full build on vblank. */
static bool menu_osd_refresh_pending = false; /* L/R live glyph rewrite on LATCH */
static bool menu_osd_nav_refresh_pending = false; /* Up/Down: vblank glyph rewrite only */
static bool menu_osd_open_pending = false;
/* True while a cold open rebuild is in flight (black-mask that path only). */
static bool menu_osd_open_rebuild = false;

static void menu_arm_pinned(void)
{
	menu_open = true;
	menu_wait_release = false;
	menu_baseline_scanline = (current_config.scanlines <= (uint32_t)SCANLINE_MENU_MODE_MAX)
		? current_config.scanlines : (uint32_t)SCANLINE_OFF;
	menu_pending_scanline = menu_baseline_scanline;
	menu_baseline_intensity = clamp_intensity_pct(current_config.intensity);
	menu_pending_intensity = menu_baseline_intensity;
	menu_baseline_ntsc = current_config.ntsc_pal_toggle;
	menu_pending_ntsc = menu_baseline_ntsc;
	menu_baseline_flash_adc = current_config.flash_adc_step_mv;
	menu_baseline_black_lift = current_config.black_ref_lift_mv;
	menu_baseline_sync_pct = current_config.sync_level_pct;
	menu_baseline_sync_delay = current_config.sync_delay;
	menu_baseline_boot_logo = current_config.boot_logo_sec;
	menu_item = 0u;
	menu_osd_refresh_pending = false;
	menu_osd_nav_refresh_pending = false;
	menu_osd_open_pending = false;
	menu_osd_open_rebuild = false;
}

void osd_menu_frame_tick(bool dvi_in_active)
{
	bool in_active = dvi_in_active;
	if (in_active) {
		osd_ur_mask_saw_active = true;
	} else if (osd_ur_mask_saw_active) {
		/* Entered vertical blank once per frame. */
		osd_ur_mask_saw_active = false;
		/* One heavy job per blank: LUT rebuild OR menu open OR glyph rewrite.
		 * Sharing a blank (intensity L/R + OSD refresh) was starving encode
		 * into late_scanline / red underrun on the next active. */
		if (intensity_lut_rebuild_pending) {
			intensity_lut_rebuild_pending = false;
			/* Sync dim-LUT mode with live scanline_mode, then rebuild. */
			dvi_scanline_mode_changed(dvi_get_scanline_mode());
			osd_ur_mask_vblank_frame_tick();
		} else {
		osd_ur_mask_vblank_frame_tick();
		if (menu_osd_open_pending && menu_open) {
			if (menu_osd_open_rebuild) {
				osd_menu_ur_mask_black(100000u); /* keep black through prepare+publish */
			}
			if (status_osd_menu_open_step()) {
				menu_osd_open_pending = false;
				if (menu_osd_open_rebuild) {
					/* Brief hold after first composite frame, then restore red. */
					osd_menu_ur_mask_black_frames(3);
					menu_osd_open_rebuild = false;
				}
			}
		} else if ((menu_osd_nav_refresh_pending || menu_osd_refresh_pending) && menu_open) {
			/* All value/navigation glyph rewrites happen in blank. */
			menu_osd_nav_refresh_pending = false;
			menu_osd_refresh_pending = false;
			show_menu_item(menu_item, menu_pending_scanline, menu_pending_intensity, menu_pending_ntsc);
		}
		} /* else: no LUT rebuild this blank */
	}
}

void osd_menu_pad_apply(const osd_menu_pad_t *cur,
	bool pause_pressed, bool b1_pressed, bool b2_pressed,
	bool left_pressed, bool right_pressed,
	bool up_pressed, bool down_pressed)
{
	const osd_menu_pad_t pad_current = *cur;
	if (!menu_open) {
		/* Open chord: Pause + B1 + B2 together. */
		if (pad_current.pause && pad_current.b1 && pad_current.b2) {
			menu_open = true;
			menu_wait_release = true;
			menu_baseline_scanline = (current_config.scanlines <= (uint32_t)SCANLINE_MENU_MODE_MAX)
				? current_config.scanlines : (uint32_t)SCANLINE_OFF;
			menu_pending_scanline = menu_baseline_scanline;
			menu_baseline_intensity = clamp_intensity_pct(current_config.intensity);
			menu_pending_intensity = menu_baseline_intensity;
			menu_baseline_ntsc = current_config.ntsc_pal_toggle;
			menu_pending_ntsc = menu_baseline_ntsc;
			menu_baseline_flash_adc = current_config.flash_adc_step_mv;
			menu_baseline_black_lift = current_config.black_ref_lift_mv;
			menu_baseline_sync_pct = current_config.sync_level_pct;
			menu_baseline_sync_delay = current_config.sync_delay;
			menu_baseline_boot_logo = current_config.boot_logo_sec;
			menu_item = 0u;
			menu_osd_refresh_pending = false;
			menu_osd_nav_refresh_pending = false;
			menu_osd_open_pending = true;
			/* Prepare while inactive; black-mask only if badge must rebuild.
			 * Warm reopen (badge still matches) is flag-only like clean close. */
			menu_osd_open_rebuild = begin_menu_item(
				menu_item, menu_pending_scanline, menu_pending_intensity, menu_pending_ntsc);
			if (menu_osd_open_rebuild) {
				osd_menu_ur_mask_black(100000u);
				__dmb();
			}
		}
	} else if (menu_wait_release) {
		/* Do not accept any menu input until the whole open chord is up. */
		if (!pad_current.pause && !pad_current.b1 && !pad_current.b2) {
			menu_wait_release = false;
		}
	} else if (b1_pressed && (menu_item == MENU_IDX_SHOT_6BIT
		|| menu_item == MENU_IDX_SHOT_24BIT)) {
#if CONSOLE_MD
		/* SMS shot path uses IMAGE_DATA. Leave that buffer out of the MD link. */
		printf("md: screenshot row, not on this build\n");
		stdio_flush();
#else
		/* A/B1: hide menu, wait complete frames, freeze, show "Saving Screenshot..."
		 * on OSD (menu_badge + menu_osd_active), FatFS write, always thaw.
		 * Underrun during dump is black; badge stays composited on lines that still
		 * encode. Do not arm post-shot black hold - that wiped OSD and looked like dead
		 * HDMI. */
		screenshot_expand_t expand = (menu_item == MENU_IDX_SHOT_6BIT)
			? SCREENSHOT_EXPAND_SHIFT6 : SCREENSHOT_EXPAND_REPLICATE;
		bool frozen = false;
		bool shot_ok = false;
		char shot_name[13];
		shot_name[0] = 0;

		/* Cancel any prior timed underrun restore; keep live picture for frame waits. */
		osd_ur_mask_until = 0;
		osd_ur_mask_frames = 0;
		/* Select black before hiding/freezing anything. Hiding the menu can
		 * starve the next TMDS line immediately; the library underrun default
		 * is red, so install the dump colour before the first possible miss. */
		dvi_set_underrun_rgb(0, 0, 0);
		__dmb();
		status_osd_hide();
		boot_logo_active = false;
		__dmb();

		bool got = capture_wait_fresh_frame(120000u)
			&& capture_wait_fresh_frame(120000u);
		if (got) {
			capture_freeze_fb();
			frozen = true;
			__dmb();

			/* Paint status into OSD overlay and keep menu_osd_active through FatFS
			 * so bright/dim encode still composites menu_badge (not wiped by a
			 * black empty_scanline_tmds mask). */
			status_osd_show_status("Saving Screenshot...");
			/* Black underrun for missed lines during dump. */
			dvi_set_underrun_rgb(0, 0, 0);
			/* Precompute Saving... TMDS strips so underrun lines keep text over black. */
			dvi_sms_underrun_osd_arm();
			__dmb();
			/* Hold ~3 frames (~100 ms @60 Hz) with pumps so badge is on-screen
			 * before the IRQ-masked erase storm. 16 dim polls alone was not
			 * enough for a visible "Saving Screenshot..." frame. */
			{
				uint32_t t_osd = time_us_32();
				while ((uint32_t)(time_us_32() - t_osd) < 100000u) {
					dvi_poll_dim_encode(IMAGE_DATA);
				}
			}

			uint32_t nz = 0;
			for (uint32_t i = 0; i < (uint32_t)IMAGE_SIZE_BYTES; i += 16u) {
				if (IMAGE_DATA[i]) {
					nz++;
				}
			}
			printf("%s: FB nonzero~~%lu (stride16), pix0=%02x expand=%s osd=%d\n", __func__,
				(unsigned long)nz, (unsigned)IMAGE_DATA[0],
				(expand == SCREENSHOT_EXPAND_SHIFT6) ? "shift6" : "replicate",
				status_osd_menu_is_active() ? 1 : 0);

			shot_ok = screenshot_write_bmp(IMAGE_DATA,
				(uint16_t)sms_pixel_width, (uint16_t)sms_pixel_height,
				expand, shot_name, sizeof(shot_name));
		} else {
			printf("%s: screenshot aborted (no fresh frame)\n", __func__);
		}

		/* Drop status OSD + underrun strip before thaw/recover so reopen owns the badge.
		 * (recover_after_flash also disarms; explicit disarm keeps order clear.) */
		dvi_sms_underrun_osd_disarm();
		status_osd_hide();
		__dmb();

		/* Always thaw even if FatFS failed - otherwise capture stays off. */
		if (frozen) {
			capture_thaw_fb();
			/* Dump path already ran recover_after_flash. A second pause/stop here
			 * was the death spiral (stop busy-hang -> force leaves core1 dead).
			 * Only re-pause when HDMI is actually sick after thaw. */
			extern struct dvi_inst dvi0;
			for (int i = 0; i < 16; i++) {
				dvi_poll_dim_encode(IMAGE_DATA);
			}
			if (!dvi_is_started(&dvi0) || dvi_pause_req != 0 ||
			    dvi0.late_scanline_ctr != 0) {
				printf("%s: post-thaw recover-v2 (started=%d late=%u req=%lu)\n",
					__func__, dvi_is_started(&dvi0) ? 1 : 0,
					(unsigned)dvi0.late_scanline_ctr,
					(unsigned long)dvi_pause_req);
				bool rec = dvi_sms_recover_after_flash(&dvi0, IMAGE_DATA);
				if (!rec) {
					printf("%s: post-thaw recover failed - retry\n", __func__);
					for (int i = 0; i < 8; i++) {
						dvi_poll_dim_encode(IMAGE_DATA);
					}
					(void)dvi_sms_recover_after_flash(&dvi0, IMAGE_DATA);
				}
			} else {
				printf("%s: post-thaw skip pause (healthy started=1 late=0)\n",
					__func__);
			}
			for (int i = 0; i < 32; i++) {
				dvi_poll_dim_encode(IMAGE_DATA);
			}
			(void)capture_wait_fresh_frame(120000u);
		}
		if (shot_ok) {
			printf("%s: screenshot ok -> %s\n", __func__, shot_name);
		} else {
			printf("%s: screenshot failed\n", __func__);
		}
		/* Restore red underrun; do NOT black-hold (that blocked OSD + stuck black). */
		osd_ur_mask_until = 0;
		osd_ur_mask_frames = 0;
		dvi_set_underrun_rgb(1, 0, 0);
		/* Reopen menu on same Screenshot row. */
		menu_osd_open_rebuild = begin_menu_item(
			menu_item, menu_pending_scanline, menu_pending_intensity, menu_pending_ntsc);
		menu_osd_open_pending = true;
		menu_osd_refresh_pending = false;
		menu_osd_nav_refresh_pending = false;
#endif
	} else if (b1_pressed && menu_item == MENU_IDX_RESET) {
		/* A/B1 on Reset: apply defaults, persist config.txt, stay open, refresh OSD.
		 * On save ok, re-baseline so a later clean close will not re-save. */
		reset_all_settings_to_defaults();
		menu_persist_config();
		menu_pending_scanline = current_config.scanlines;
		menu_pending_intensity = current_config.intensity;
		menu_pending_ntsc = !!current_config.ntsc_pal_toggle;
		if (!scanline_cfg_dirty) {
			menu_baseline_scanline = menu_pending_scanline;
			menu_baseline_intensity = menu_pending_intensity;
			menu_baseline_ntsc = menu_pending_ntsc;
			menu_baseline_flash_adc = current_config.flash_adc_step_mv;
			menu_baseline_black_lift = current_config.black_ref_lift_mv;
			menu_baseline_sync_pct = current_config.sync_level_pct;
			menu_baseline_sync_delay = current_config.sync_delay;
			menu_baseline_boot_logo = current_config.boot_logo_sec;
		}
		if (menu_osd_open_pending || status_osd_menu_open_busy()) {
			menu_osd_open_rebuild = begin_menu_item(
				menu_item, menu_pending_scanline, menu_pending_intensity, menu_pending_ntsc);
			menu_osd_open_pending = true;
			menu_osd_refresh_pending = false;
			menu_osd_nav_refresh_pending = false;
			if (menu_osd_open_rebuild) {
				osd_menu_ur_mask_black(100000u);
			}
		} else {
			menu_osd_refresh_pending = true;
		}
	} else if (pause_pressed || b1_pressed || b2_pressed) {
		/* Close on B1 (non-Reset)/B2/Pause. Values already live from L/R; no revert. */
		menu_open = false;
		menu_osd_refresh_pending = false;
		menu_osd_nav_refresh_pending = false;
		menu_osd_open_pending = false;
		menu_osd_open_rebuild = false;
		if (current_config.scanlines != menu_baseline_scanline
			|| current_config.intensity != menu_baseline_intensity
#ifdef VIDEO_MODE_PAL60
			|| current_config.ntsc_pal_toggle != menu_baseline_ntsc
#endif
			|| current_config.flash_adc_step_mv != menu_baseline_flash_adc
			|| current_config.black_ref_lift_mv != menu_baseline_black_lift
			|| current_config.sync_level_pct != menu_baseline_sync_pct
			|| current_config.sync_delay != menu_baseline_sync_delay
			|| current_config.boot_logo_sec != menu_baseline_boot_logo
		) {
			/* Dirty: black underrun, flag hide, save, restore red. */
			menu_close_dirty_save();
		} else {
			/* Clean close: flags only - no underrun colour change, no printf. */
			status_osd_hide();
		}
	} else if ((left_pressed || right_pressed) && menu_item != MENU_IDX_RESET
		&& menu_item != MENU_IDX_FW_VER && menu_item != MENU_IDX_SHOT_6BIT
		&& menu_item != MENU_IDX_SHOT_24BIT) {
		/* Live preview: value applies now; OSD glyphs next LATCH.
		 * Reset row: L/R ignored (A/B1 triggers reset). */
		if (menu_item == MENU_IDX_SCANLINE) {
			menu_pending_scanline = scanline_cycle_mode(
				menu_pending_scanline, left_pressed ? -1 : 1);
			apply_scanline_mode(menu_pending_scanline, false, false);
		} else if (menu_item == MENU_IDX_INTENSITY) {
			if (left_pressed) {
				menu_pending_intensity = (menu_pending_intensity == 0u)
					? 100u : menu_pending_intensity - 10u;
			} else {
				menu_pending_intensity = (menu_pending_intensity >= 100u)
					? 0u : menu_pending_intensity + 10u;
			}
			apply_scanline_intensity(menu_pending_intensity, false, false);
#ifdef VIDEO_MODE_PAL60
		} else if (menu_item == MENU_IDX_FRAMERATE) {
			menu_pending_ntsc = !menu_pending_ntsc;
			apply_video_rate(menu_pending_ntsc, false);
#endif
		} else if (menu_item == MENU_IDX_FLASH_ADC) {
			int32_t v = current_config.flash_adc_step_mv + (left_pressed ? -10 : 10);
			current_config.flash_adc_step_mv = clamp_mv_adj(v);
			reapply_flash_adc_from_config();
		} else if (menu_item == MENU_IDX_BLACK_LIFT) {
			int32_t v = current_config.black_ref_lift_mv + (left_pressed ? -10 : 10);
			current_config.black_ref_lift_mv = clamp_mv_adj(v);
			reapply_flash_adc_from_config();
		} else if (menu_item == MENU_IDX_SYNC_LEVEL) {
			int32_t v = (int32_t)current_config.sync_level_pct + (left_pressed ? -5 : 5);
			if (v < 0) {
				v = 100;
			} else if (v > 100) {
				v = 0;
			}
			current_config.sync_level_pct = clamp_sync_level_pct((uint32_t)v);
			reapply_csync_from_config();
		} else if (menu_item == MENU_IDX_SYNC_DELAY) {
			uint32_t d = current_config.sync_delay;
			if (left_pressed) {
				d = (d == 0u) ? 31u : (d - 1u);
			} else {
				d = (d >= 31u) ? 0u : (d + 1u);
			}
			current_config.sync_delay = clamp_sync_delay(d);
			apply_sync_delay_from_config();
		} else if (menu_item == MENU_IDX_BOOT_LOGO) {
			uint32_t s = current_config.boot_logo_sec;
			if (left_pressed) {
				s = (s == 0u) ? BOOT_LOGO_SEC_MAX : (s - 1u);
			} else {
				s = (s >= BOOT_LOGO_SEC_MAX) ? 0u : (s + 1u);
			}
			current_config.boot_logo_sec = s;
		}
		if (menu_osd_open_pending || status_osd_menu_open_busy()) {
			/* Rare: nav during staged open; retarget open buffer. */
			menu_osd_open_rebuild = begin_menu_item(
				menu_item, menu_pending_scanline, menu_pending_intensity, menu_pending_ntsc);
			menu_osd_open_pending = true;
			menu_osd_refresh_pending = false;
			menu_osd_nav_refresh_pending = false;
			if (menu_osd_open_rebuild) {
				osd_menu_ur_mask_black(100000u);
			}
		} else {
			menu_osd_refresh_pending = true;
		}
	} else if (up_pressed || down_pressed) {
		uint32_t prev_item = menu_item;
		if (down_pressed) {
			menu_item = (menu_item + 1u) % MENU_ITEM_COUNT;
		} else {
			menu_item = (menu_item == 0u) ? (MENU_ITEM_COUNT - 1u) : (menu_item - 1u);
		}
		/* Format the line that would be shown after this Up/Down. */
		char ud_text[BOOT_LOGO_NCHARS + 1];
		format_menu_item(menu_item, menu_pending_scanline, menu_pending_intensity,
			menu_pending_ntsc, ud_text, sizeof(ud_text));
		/* If index and rendered OSD string are unchanged - or the displayed
		 * line would not change - do NOT schedule OSD rebuild / partial
		 * glyph update / black mask (deferred redraw starves encode -> red).
		 * Keep L/R live preview behaviour. */
		if (menu_item == prev_item || menu_osd_body_eq(ud_text)) {
			menu_osd_refresh_pending = false;
			menu_osd_nav_refresh_pending = false;
		} else if (menu_osd_open_pending || status_osd_menu_open_busy()) {
			menu_osd_open_rebuild = begin_menu_item(
				menu_item, menu_pending_scanline, menu_pending_intensity, menu_pending_ntsc);
			menu_osd_open_pending = true;
			menu_osd_refresh_pending = false;
			menu_osd_nav_refresh_pending = false;
			if (menu_osd_open_rebuild) {
				osd_menu_ur_mask_black(100000u);
			}
		} else {
			/* Defer glyph rewrite to next vblank (not LATCH / mid-active). */
			menu_osd_nav_refresh_pending = true;
			menu_osd_refresh_pending = false;
		}
	}
}

