#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Per-channel expand of RGB222 (2 bits) into 8-bit BMP samples. */
typedef enum {
	/* <<6 only: 0x00 / 0x40 / 0x80 / 0xC0 (raw 6-bit look). */
	SCREENSHOT_EXPAND_SHIFT6 = 0,
	/* Bit-replicate: 0x00 / 0x55 / 0xAA / 0xFF. */
	SCREENSHOT_EXPAND_REPLICATE = 1,
} screenshot_expand_t;

/* Stream IMAGE_DATA (RGB222, 1 byte/pix) to a 24bpp Windows BMP on FatFS.
 * Filename SHOT000.BMP .. SHOT999.BMP (first free). Returns true on success.
 * name_out receives the 8.3 name when non-NULL (at least 13 bytes). */
bool screenshot_write_bmp(const uint8_t *fb, uint16_t width, uint16_t height,
	screenshot_expand_t expand, char *name_out, size_t name_out_len);

#ifdef __cplusplus
}
#endif
