#pragma once

#include <stdint.h>
#include <stdbool.h>

// ---------------------------------------------------------------------------
// Boot logo overlay — C64 PETSCII 8×8 face, chamfered badge, DVI composite
// ---------------------------------------------------------------------------

#define BOOT_LOGO_MS          5000
#define BOOT_LOGO_SCALE       1
#define BOOT_LOGO_FONT_W      8
#define BOOT_LOGO_FONT_H      8
// PETSCII cells are 8×8 with spacing baked into the glyph; no extra +1 gap.
#define BOOT_LOGO_ADVANCE     (BOOT_LOGO_FONT_W * BOOT_LOGO_SCALE)
#define BOOT_LOGO_MARGIN_X    4
#define BOOT_LOGO_MARGIN_Y    4
#define BOOT_LOGO_NCHARS      11  // "RGBlast SMS"
#define BOOT_LOGO_PAD_X       4
#define BOOT_LOGO_PAD_Y       3
#define BOOT_LOGO_CHAMFER     2
#define BOOT_LOGO_TEXT_W      (BOOT_LOGO_ADVANCE * BOOT_LOGO_NCHARS)
#define BOOT_LOGO_TEXT_H      (BOOT_LOGO_FONT_H * BOOT_LOGO_SCALE)
#define BOOT_LOGO_W           (BOOT_LOGO_TEXT_W + 2 * BOOT_LOGO_PAD_X)
#define BOOT_LOGO_H           (BOOT_LOGO_TEXT_H + 2 * BOOT_LOGO_PAD_Y)
#define BOOT_LOGO_TRANSPARENT 0xff

#define PIX6_WHITE            0x3f
#define PIX6_RED              0x30  // R2=3
#define PIX6_GREEN            0x0c  // G2=3
#define PIX6_BLUE             0x03  // B2=3
#define PIX6_LOGO_BG          0x00  // black plate
#define PIX6_LOGO_BORDER      0x2a  // soft white rim (R/G/B = 2)

// Transparent DVI overlay splash (composited over capture FB).
void boot_logo_init(void);
void boot_logo_composite_scanline(uint16_t *dst, uint16_t vis_y, uint16_t width);
