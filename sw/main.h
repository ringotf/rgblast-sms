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
// Left is wired. Right pin assignment TBD — leave AUDIO_RIGHT_PIN_VALID 0 until confirmed.
#define sms_audio_pin 29 //28 //SWAPPED TO TEST NOISE
#define AUDIO_ADC_LEFT_INPUT 3 //2 //SWAPPED TO TEST NOISE

// TODO: confirm right audio pin (GPIO + ADC input). Former black-ref GPIO29/ADC3 is a candidate only.
#define sms_audio_right_pin 28 //29 //SWAPPED TO TEST NOISE
#define AUDIO_ADC_RIGHT_INPUT 2 //3 //SWAPPED TO TEST NOISE
#define AUDIO_RIGHT_PIN_VALID 0

// HDMI HPD (GP26): 10k/20k from pin 19. High = sink present.
#define HPD_PIN 26



typedef struct {
    uint32_t identifier;
    uint32_t version;
    uint32_t ntsc_pal_toggle;
    uint32_t scanlines; /* 0 off, 1-2 RGB6 LUT, 3 Solid(+intensity), 5-6 RGB15 LUT, 7 blend; all 16bpp dim share RGB555; 4=legacy grey migrated */
    uint32_t intensity; /* effect strength 0..100 step 10 (100=darkest, 0=none); default 50 */
    int32_t  flash_adc_step_mv; /* offset to base 200 mV step; -100..+100 step 10; default 0 */
    int32_t  black_ref_lift_mv; /* offset to base 100 mV black lift; -100..+100 step 10; default 0 */
    uint32_t sync_level_pct;    /* CSYNC PWM lo->hi percent; 0..100 step 5; default 30 */
    uint32_t boot_logo_enable;  /* 0=off 1=on; default 1 */
} Config;

extern Config current_config;

/* Primary persistence: FatFS MSC file config.txt (scanlines / intensity / rate /
 * flash_adc_step_mv / black_ref_lift_mv / sync_level_pct / boot_logo).
 * Missing/corrupt file -> apply_defaults (scanlines=0) and rewrite config.txt. */


//extern const uint8_t __flash_config_start[];

// Flash map inside the 1 MiB firmware reserve (FatFS starts at 0x100000, untouched):
//   UF2/firmware image must stay below FLASH_LOGO_OFFSET.
//   [FLASH_LOGO_OFFSET, FLASH_CONFIG_OFFSET)  boot logo slot (hdr + up to 128×128)
//   [FLASH_CONFIG_OFFSET, 0x100000)           reserved (legacy binary config unused; txt-only now)
#define FLASH_LOGO_OFFSET   0xFA000u
#define FLASH_CONFIG_OFFSET (0x100000u - 4096u) /* 0xFF000 */
#define FLASH_LOGO_SIZE     (FLASH_CONFIG_OFFSET - FLASH_LOGO_OFFSET) /* 20 KiB */

//#define FLASH_CONFIG_OFFSET ((uint32_t)__flash_config_start - XIP_BASE)
#define CONFIG_IDENTIFIER 0x52474253 //ASCII "RGBS"
#define CONFIG_VERSION 0x06 /* in-RAM marker only; config.txt is not version-gated */

/* Shared with osd_menu.c (config clamps / live apply glue). */
uint32_t clamp_intensity_pct(uint32_t v);
int32_t clamp_mv_adj(int32_t v);
uint32_t clamp_sync_level_pct(uint32_t v);
void config_apply_defaults(void);
bool save_config(void);
void apply_video_rate(bool ntsc, bool mark_dirty);
void reapply_flash_adc_from_config(void);
void reapply_csync_from_config(void);

extern volatile bool scanline_cfg_dirty;
extern uint32_t scanline_cfg_dirty_at;

