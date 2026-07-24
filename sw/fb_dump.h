#pragma once

#include <stdbool.h>
#include <stdint.h>

// When true, frame_arm_isr skips DMA re-arm so IMAGE_DATA stays frozen
// while core0 dumps a tear-free snapshot over CDC.
extern volatile bool fb_hold;

void fb_dump_init(void);

// Poll CDC for a frame request ('\\n' / '\\r' / 'F') and send packed FB.
void fb_dump_task(void);
