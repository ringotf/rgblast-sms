#ifndef DVI_SMS_LAYOUT_H
#define DVI_SMS_LAYOUT_H

/* Pixel layouts for this firmware. Included from libdvi/dvi_config_defs.h.
 * Preprocessor only: that header is also included from assembly. */

/* 12bpp RGB444, used by the GG encode path in libdvi/dvi.c. */

#ifndef DVI_12BPP_RED_MSB
#define DVI_12BPP_RED_MSB 11
#endif

#ifndef DVI_12BPP_RED_LSB
#define DVI_12BPP_RED_LSB 8
#endif

#ifndef DVI_12BPP_GREEN_MSB
#define DVI_12BPP_GREEN_MSB 7
#endif

#ifndef DVI_12BPP_GREEN_LSB
#define DVI_12BPP_GREEN_LSB 4
#endif

#ifndef DVI_12BPP_BLUE_MSB
#define DVI_12BPP_BLUE_MSB 3
#endif

#ifndef DVI_12BPP_BLUE_LSB
#define DVI_12BPP_BLUE_LSB 0
#endif

/* 6bpp RGB222 in the low 6 bits. libdvi's prepare_scanline_6bpp path. */

#ifndef DVI_6BPP_RED_MSB
#define DVI_6BPP_RED_MSB 5
#endif

#ifndef DVI_6BPP_RED_LSB
#define DVI_6BPP_RED_LSB 4
#endif

#ifndef DVI_6BPP_GREEN_MSB
#define DVI_6BPP_GREEN_MSB 3
#endif

#ifndef DVI_6BPP_GREEN_LSB
#define DVI_6BPP_GREEN_LSB 2
#endif

#ifndef DVI_6BPP_BLUE_MSB
#define DVI_6BPP_BLUE_MSB 1
#endif

#ifndef DVI_6BPP_BLUE_LSB
#define DVI_6BPP_BLUE_LSB 0
#endif

/* 15bpp RGB555 for the Mega Drive capture word: R in 14:10, G in 9:5, B in 4:0. */

#ifndef DVI_15BPP_RED_MSB
#define DVI_15BPP_RED_MSB 14
#endif

#ifndef DVI_15BPP_RED_LSB
#define DVI_15BPP_RED_LSB 10
#endif

#ifndef DVI_15BPP_GREEN_MSB
#define DVI_15BPP_GREEN_MSB 9
#endif

#ifndef DVI_15BPP_GREEN_LSB
#define DVI_15BPP_GREEN_LSB 5
#endif

#ifndef DVI_15BPP_BLUE_MSB
#define DVI_15BPP_BLUE_MSB 4
#endif

#ifndef DVI_15BPP_BLUE_LSB
#define DVI_15BPP_BLUE_LSB 0
#endif

#endif
