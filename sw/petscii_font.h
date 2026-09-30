#pragma once

#include <stdint.h>

/* 8x8 PETSCII-style glyphs for boot splash + OSD menu labels.
 * Returns pointer to 8 row bitmasks (MSB = leftmost pixel), or NULL if unknown. */
const uint8_t *petscii_glyph_rows(char c);
