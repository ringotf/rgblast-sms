#pragma once

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Bump arena for pngle's internal calloc (palette, scanline_ringbuf, etc.).
 * Call boot_logo_png_scratch_begin before each decode; free is a no-op. */
void boot_logo_png_scratch_begin(void *base, size_t bytes);
void *boot_logo_png_calloc(size_t nmemb, size_t size);
void boot_logo_png_free(void *ptr);

#ifdef __cplusplus
}
#endif
