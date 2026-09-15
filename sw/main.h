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


#define sms_v_lines_to_skip_pal 44 /// 45 
#define sms_v_lines_to_skip_ntsc  16 //"ntsc" mode on a pal sms???

#ifdef VIDEO_MODE_NTSC
#define sms_v_lines_to_skip sms_v_lines_to_skip_ntsc
#endif
#ifdef VIDEO_MODE_PAL
#define sms_v_lines_to_skip sms_v_lines_to_skip_pal
#endif
#ifdef VIDEO_MODE_PAL60
#define sms_v_lines_to_skip sms_v_lines_to_skip_ntsc
#endif

#define sms_pixel_width 320 /// 256 //256 //256
#define sms_pixel_height 240 /// 192 //190 //192

// Capture includes top overscan (stored in FB; DVI starts at sms_v_lines_to_skip).
// Map SM packs 5×6bpp per word ⇒ total pixels must be multiple of 5 (320 already is).
#define sms_capture_lines_raw  (sms_v_lines_to_skip + sms_pixel_height)
#define scanlines_in_active_area  (((sms_capture_lines_raw + 4) / 5) * 5)

// Legacy core1 LUT (optional; map SM now does 3→2). Kept for reference / undo.
extern unsigned char SIX_BIT_LUT[512];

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
} Config;

//extern const uint8_t __flash_config_start[];

#define FLASH_CONFIG_OFFSET (1024 * 1024)

//#define FLASH_CONFIG_OFFSET ((uint32_t)__flash_config_start - XIP_BASE)
#define CONFIG_IDENTIFIER 0x52474253 //ASCII "RGBS"
#define CONFIG_VERSION 0x01