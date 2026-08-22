#pragma once

#include <stdbool.h>
#include <stdint.h>

// When true, frame_arm_isr skips DMA re-arm so IMAGE_DATA stays frozen
// while core0 dumps a tear-free snapshot over CDC.
extern volatile bool fb_hold;

// Dump crop inside the 320x240 SMS active area (USB viewer only; DVI full FB).
// Left must stay a multiple of 5 (packed 5 pix/word).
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

void fb_dump_init(void);

// Poll CDC: '\\n' / '\\r' / 'F' → one packed RGB6 crop frame (request/response).
void fb_dump_task(void);
