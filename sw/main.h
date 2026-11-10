#include <stdint.h>
#include <stdbool.h>

#pragma once



#define sms_clock_pal_khz 53203.0f
#define sms_clock_ntsc_khz 53693.0f

#ifdef VIDEO_MODE_NTSC
#define sms_clock_khz sms_clock_ntsc_khz
#endif
#ifdef VIDEO_MODE_PAL
#define sms_clock_khz sms_clock_pal_khz
#endif
#ifdef VIDEO_MODE_PAL60
#define sms_clock_khz sms_clock_pal_khz
#endif

#define pixels_in_scanline 320 //250 //256 


#define sms_v_lines_to_skip_pal 43 /// 44 /// 45 
#define sms_v_lines_to_skip_ntsc  16 //"ntsc" mode on a pal sms???

#define sms_pixel_width 320 /// 256 //256 //256
#define sms_pixel_height 240 /// 192 //190 //192

// Capture is active height only (PIO skips overscan).
#define scanlines_in_active_area  sms_pixel_height

#ifdef CONSOLE_MD
/* Mega Drive capture from md-RP2350. SMS pixels_in_scanline above stays 320. */
#define md_pixels_in_scanline 366
#define md_v_lines_to_skip_pal 20
#define md_v_lines_to_skip_ntsc 0
#if defined(VIDEO_MODE_PAL)
#define md_v_lines_to_skip md_v_lines_to_skip_pal
#else
#define md_v_lines_to_skip md_v_lines_to_skip_ntsc
#endif
#define md_pixel_width 320
#define md_pixel_height 240
#define md_pixel_x_offset_dvi 46
#define md_scanlines_in_active_area (md_pixel_height + md_v_lines_to_skip + 20)
#define md_image_pixels (md_pixels_in_scanline * md_scanlines_in_active_area)
#endif

extern volatile uint16_t sms_v_lines_to_skip;

// Boot splash: transparent logo plane composited in DVI (not in capture FB).
#include "boot_logo.h"



//#define sms_pixel_x_offset 370 
#define sms_pixel_x_offset_dvi 0 /// 37 



#ifndef DVI_VERTICAL_REPEAT_SMS
#define DVI_VERTICAL_REPEAT_SMS 2
#endif



//#define LED_PIN  25 //PICO_DEFAULT_LED_PIN


// ADC stereo audio capture (video refs no longer use ADC).
// Left is wired. Right pin assignment TBD â€” leave AUDIO_RIGHT_PIN_VALID 0 until confirmed.
#define sms_audio_pin 44 //28 //SWAPPED TO TEST NOISE
#define AUDIO_ADC_LEFT_INPUT 4 //2 //SWAPPED TO TEST NOISE

// TODO: confirm right audio pin (GPIO + ADC input). GP29/ADC3 is the left input.
#define sms_audio_right_pin 45 //29 //SWAPPED TO TEST NOISE
#define AUDIO_ADC_RIGHT_INPUT 5 //3 //SWAPPED TO TEST NOISE
#define AUDIO_RIGHT_PIN_VALID 0

// HDMI HPD (GP26): 10k/20k from pin 19. High = sink present.
#define HPD_PIN 26



/* Scanline dim modes. OSD menu cycles 0..3; Blend kept for encode only (not in menu).
 * Indices match the OSD cycle; SCANLINE_RGB565_* enum names kept for config.txt values. */
typedef enum {
    SCANLINE_OFF = 0,
    SCANLINE_SOLID = 1,
    SCANLINE_RGB565_DIM = 2,
    SCANLINE_RGB565_LUMA = 3,
    SCANLINE_BLEND = 4, /* encode path only; hidden from OSD / config menu */
} scanline_mode_t;

#define SCANLINE_MENU_MODE_MAX SCANLINE_RGB565_LUMA /* last menu-visible mode (0..3) */

typedef struct {
    uint32_t identifier;
    uint32_t version;
    uint32_t ntsc_pal_toggle;
    uint32_t scanlines; /* scanline_mode_t: 0 Off, 1 Solid(+intensity), 2 Dim, 3 Luma; 4 Blend encode-only unused in menu */
    uint32_t intensity; /* effect strength 0..100 step 10 (100=darkest, 0=none); default 50 */
    int32_t  flash_adc_step_mv; /* offset to base 200 mV step; -100..+100 step 10; default 0 */
    int32_t  black_ref_lift_mv; /* offset to base 100 mV black lift; -100..+100 step 10; default 0 */
    uint32_t sync_level_pct;    /* CSYNC PWM lo->hi percent; 0..100 step 5; default 30 */
    uint32_t sync_delay;        /* CSYNC-rise stall before line capture; 0..31 step 1; default 12 */
    uint32_t boot_logo_sec;     /* splash seconds; 0=off, 1..30; default 5 */
} Config;

extern Config current_config;

/* Primary persistence: FatFS MSC file config.txt (scanlines / intensity / rate /
 * flash_adc_step_mv / black_ref_lift_mv / sync_level_pct / sync_delay / boot_logo_sec).
 * Missing/corrupt file -> apply_defaults (scanlines=0) and rewrite config.txt. */


//extern const uint8_t __flash_config_start[];

// Flash map (16 MiB chip; FatFS/MSC ~10 MiB @ 0x600000 - see flash_fat.c):
//   [0, 0x100000)           firmware; boot logo is RAM-only each boot
//   [FLASH_CONFIG_OFFSET, 0x100000)  reserved (legacy binary config unused; txt-only)
//   [0x100000, 0x600000)    spare / buffers (not FatFS)
//   [0x600000, 0x1000000)   FatFS / USB MSC
#define FLASH_CONFIG_OFFSET (0x100000u - 4096u) /* 0xFF000 */

//#define FLASH_CONFIG_OFFSET ((uint32_t)__flash_config_start - XIP_BASE)
#define CONFIG_IDENTIFIER 0x52474253 //ASCII "RGBS"
#define CONFIG_VERSION 0x06 /* in-RAM marker only; config.txt is not version-gated */

/* OSD firmware version string. RGBLAST_SMS_FW_VER is injected by CMake from
 * RGBLAST_SMS_VERSION (-DRGBLAST_SMS_FW_VER="X.Y.Z"); do not hard-code it here. */
#ifndef RGBLAST_SMS_FW_VER
#error "RGBLAST_SMS_FW_VER must come from CMake RGBLAST_SMS_VERSION"
#endif
/* 24 glyphs: menu body is BOOT_LOGO_NCHARS-2 after the "^ " cue. */
#define RGBLAST_SMS_FW_VER_OSD "RGBlast-SMS Ver: " RGBLAST_SMS_FW_VER
_Static_assert(sizeof(RGBLAST_SMS_FW_VER_OSD) - 1u <= (BOOT_LOGO_NCHARS - 2u),
	"FW version OSD line exceeds menu glyph width");

/* Capture FB: 320x240 RGB222 (one byte/pix). Used by screenshot + DVI. */
#define IMAGE_SIZE_PIXELS (pixels_in_scanline * scanlines_in_active_area)
#define IMAGE_SIZE_BYTES  IMAGE_SIZE_PIXELS
extern uint8_t IMAGE_DATA[];
extern volatile uint32_t frame_arm_count;

/* Freeze FB for FatFS dump: stop capture+vsync DMA/arm IRQ (FB stays for DVI).
 * Thaw rearms capture like post-pause resume and waits for a fresh frame. */
bool capture_wait_fresh_frame(uint32_t timeout_us);
void capture_freeze_fb(void);
void capture_thaw_fb(void);

/* Shared with osd_menu.c (config clamps / live apply glue). */
uint32_t clamp_intensity_pct(uint32_t v);
int32_t clamp_mv_adj(int32_t v);
uint32_t clamp_sync_level_pct(uint32_t v);
uint32_t clamp_sync_delay(uint32_t v);
void config_apply_defaults(void);
bool save_config(void);
void apply_video_rate(bool ntsc, bool mark_dirty);
void reapply_flash_adc_from_config(void);
void reapply_csync_from_config(void);
void apply_sync_delay_from_config(void);

extern volatile bool scanline_cfg_dirty;
extern uint32_t scanline_cfg_dirty_at;


void core1_encode_reenter(void);
