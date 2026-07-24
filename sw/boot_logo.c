#include <string.h>
#include <stdint.h>
#include <stdbool.h>

#include "pico/stdlib.h"
#include "pico/platform.h"

#include "boot_logo.h"

// ---------------------------------------------------------------------------
// Boot logo overlay — C64 PETSCII 8×8 face, chamfered badge, DVI composite
// ---------------------------------------------------------------------------



static uint8_t boot_logo_pix[BOOT_LOGO_H][BOOT_LOGO_W];
static volatile bool boot_logo_active = false;
static uint32_t boot_logo_deadline_us = 0;

// C64 character ROM style (8×8, bit7 = left … bit0 = right).
// Uppercase from set 1; lowercase from set 2 (lowercase/uppercase mode).
// Bottom row is blank (line gap) as in the real chargen.
// Source: Commodore 64 character ROM (901225-01) layout — public hardware dump.
static const uint8_t *petscii_glyph_rows(char c)
{
	static const uint8_t R[8] = { 0x7c, 0x66, 0x66, 0x7c, 0x6c, 0x66, 0x66, 0x00 };
	static const uint8_t G[8] = { 0x3c, 0x66, 0x60, 0x6e, 0x66, 0x66, 0x3c, 0x00 };
	static const uint8_t B[8] = { 0x7c, 0x66, 0x66, 0x7c, 0x66, 0x66, 0x7c, 0x00 };
	static const uint8_t S[8] = { 0x3c, 0x66, 0x60, 0x3c, 0x06, 0x66, 0x3c, 0x00 };
	static const uint8_t M[8] = { 0x63, 0x77, 0x7f, 0x6b, 0x63, 0x63, 0x63, 0x00 };
	static const uint8_t la[8] = { 0x00, 0x00, 0x3c, 0x06, 0x3e, 0x66, 0x3e, 0x00 };
	static const uint8_t ll[8] = { 0x38, 0x18, 0x18, 0x18, 0x18, 0x18, 0x3c, 0x00 };
	static const uint8_t ls[8] = { 0x00, 0x00, 0x3c, 0x60, 0x3c, 0x06, 0x7c, 0x00 };
	static const uint8_t lt[8] = { 0x18, 0x18, 0x7e, 0x18, 0x18, 0x18, 0x0e, 0x00 };

	switch (c) {
	case 'R': return R;
	case 'G': return G;
	case 'B': return B;
	case 'S': return S;
	case 'M': return M;
	case 'a': return la;
	case 'l': return ll;
	case 's': return ls;
	case 't': return lt;
	default: return NULL;
	}
}

// True if (x,y) is outside a w×h rect with diagonal chamfer of size c on each corner.
static bool logo_outside_chamfer(int x, int y, int w, int h, int c)
{
	if (x < 0 || y < 0 || x >= w || y >= h) {
		return true;
	}
	if (c <= 0) {
		return false;
	}
	if (x + y < c) {
		return true;
	}
	if ((w - 1 - x) + y < c) {
		return true;
	}
	if (x + (h - 1 - y) < c) {
		return true;
	}
	if ((w - 1 - x) + (h - 1 - y) < c) {
		return true;
	}
	return false;
}

// Chamfered black plate + 1px soft-white border (outer rim).
static void logo_draw_badge(void)
{
	const int w = BOOT_LOGO_W;
	const int h = BOOT_LOGO_H;
	const int c = BOOT_LOGO_CHAMFER;
	const int c_in = (c > 1) ? (c - 1) : 0;

	for (int y = 0; y < h; y++) {
		for (int x = 0; x < w; x++) {
			if (logo_outside_chamfer(x, y, w, h, c)) {
				continue; // leave transparent
			}
			// Border = inside outer chamfer, outside 1px-inset chamfer.
			if (logo_outside_chamfer(x - 1, y - 1, w - 2, h - 2, c_in)) {
				boot_logo_pix[y][x] = PIX6_LOGO_BORDER;
			} else {
				boot_logo_pix[y][x] = PIX6_LOGO_BG;
			}
		}
	}
}

static void logo_draw_char(int x0, int y0, char c, uint8_t pix6)
{
	if (c == ' ') {
		return;
	}
	const uint8_t *rows = petscii_glyph_rows(c);
	if (!rows) {
		return;
	}
	const int scale = BOOT_LOGO_SCALE;
	const int msb = BOOT_LOGO_FONT_W - 1;
	for (int row = 0; row < BOOT_LOGO_FONT_H; row++) {
		uint8_t bits = rows[row];
		for (int col = 0; col < BOOT_LOGO_FONT_W; col++) {
			if (!(bits & (1u << (msb - col)))) {
				continue;
			}
			for (int sy = 0; sy < scale; sy++) {
				for (int sx = 0; sx < scale; sx++) {
					int x = x0 + col * scale + sx;
					int y = y0 + row * scale + sy;
					if (x >= 0 && y >= 0 && x < BOOT_LOGO_W && y < BOOT_LOGO_H) {
						boot_logo_pix[y][x] = pix6;
					}
				}
			}
		}
	}
}

static void logo_draw_string(int x0, int y0, const char *s, uint8_t pix6)
{
	int x = x0;
	for (; *s; s++) {
		logo_draw_char(x, y0, *s, pix6);
		x += BOOT_LOGO_ADVANCE;
	}
}

// Build transparent overlay plane; DVI composites it for BOOT_LOGO_MS.
void boot_logo_init(void)
{
	memset(boot_logo_pix, BOOT_LOGO_TRANSPARENT, sizeof(boot_logo_pix));
	logo_draw_badge();

	const int advance = BOOT_LOGO_ADVANCE;
	const int tx = BOOT_LOGO_PAD_X;
	const int ty = BOOT_LOGO_PAD_Y;
	logo_draw_char(tx + 0 * advance, ty, 'R', PIX6_RED);
	logo_draw_char(tx + 1 * advance, ty, 'G', PIX6_GREEN);
	logo_draw_char(tx + 2 * advance, ty, 'B', PIX6_BLUE);
	logo_draw_string(tx + 3 * advance, ty, "last", PIX6_WHITE);

	// “SMS” in the same PETSCII face as the wordmark (white).
	logo_draw_string(tx + 8 * advance, ty, "SMS", PIX6_WHITE);

	boot_logo_deadline_us = 0; // armed on first DVI line so setup time does not eat the splash
	boot_logo_active = true;
}

// Called from DVI core each visible scanline after FB unpack into dst[0..width).
// vis_y is 0 at the top of the SMS active crop (not raw FB / overscan).
void __not_in_flash_func(boot_logo_composite_scanline)(uint16_t *dst, uint16_t vis_y, uint16_t width)
{
	if (!boot_logo_active) {
		return;
	}
	if (boot_logo_deadline_us == 0) {
		boot_logo_deadline_us = time_us_32() + (uint32_t)BOOT_LOGO_MS * 1000u;
	} else if ((int32_t)(time_us_32() - boot_logo_deadline_us) >= 0) {
		boot_logo_active = false;
		return;
	}
	if (vis_y < BOOT_LOGO_MARGIN_Y) {
		return;
	}
	uint16_t row = (uint16_t)(vis_y - BOOT_LOGO_MARGIN_Y);
	if (row >= BOOT_LOGO_H) {
		return;
	}
	const uint16_t x0 = BOOT_LOGO_MARGIN_X;
	if (x0 >= width) {
		return;
	}
	uint16_t n = BOOT_LOGO_W;
	if ((uint16_t)(x0 + n) > width) {
		n = (uint16_t)(width - x0);
	}
	const uint8_t *src = boot_logo_pix[row];
	uint16_t *out = dst + x0;
	for (uint16_t x = 0; x < n; x++) {
		uint8_t p = src[x];
		if (p != BOOT_LOGO_TRANSPARENT) {
			out[x] = p;
		}
	}
}
