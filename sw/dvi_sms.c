#include <stdio.h>
#include <string.h>

#include "hardware/gpio.h"
#include "hardware/sync.h"
#include "pico/platform.h"
#include "pico/time.h"
#include "pico/multicore.h"

#include "dvi_sms.h"
#include "libdvi/tmds_encode.h"
#include "main.h"

/* Relaunch target after force_restart kills a hung encode core. */
void core1_encode_reenter(void);
#include "petscii_font.h"

#define __dvi_func(f) __not_in_flash_func(f)

/* aligned(8): RGB332 expand uses an 8-pixel loop only when the source is 8-aligned. */
static uint8_t empty_scanline[320] __attribute__((aligned(8)));
/* Line scratch only (full 16-bit FB overflows RAM). Blend dim still uses
 * encode_line16 (RGB565) on core0. Off/Solid/Dim/Luma bright use RGB222
 * identity TMDS (bit-replicate 00/55/AA/FF = "24-bit" look).
 * Dim dim: RGB222 -> identity8 RGB888 * intensity -> 64-entry TMDS LUT (no RGB565).
 * Luma dim: same pal24 tables, luma-aware RGB888 scale (2R+5G+B) then TMDS.
 * Dim/Luma dim OSD: one-pass dim_pal24 + 2-colour white/blue (core0; keep).
 * Bright Off/Solid/Dim/Luma + Off dim: RGB222 logo/OSD composite then identity.
 * (Pre one-pass/stamp experiments — menu OSD works; boot logo may still underrun.)
 * Solid dim non-OSD uses finer 8-bit gray TMDS (11 intensity steps).
 * Blend bright still uses RGB222->RGB332 LUT then 8bpp.
 */
static uint16_t encode_line16[320] __attribute__((aligned(4)));
/* Blend bright: RGB222 -> RGB332 scratch. Solid dim OSD rows: flat+badge composite
 * before identity. Off/Solid/Dim/Luma bright+Off dim: RGB222 composite then identity.
 * Solid dim non-OSD: unused (precomputed TMDS fill). */
static uint8_t encode_line8[320] __attribute__((aligned(8)));
/* RGB222 index -> RGB332 byte for Blend bright 8bpp encode. */
static uint8_t bright_rgb332_lut[64];
/* OSD stamp base / Blend fallback: RGB222 index -> uint16 RGB565. */
static uint16_t scanline_lut16_off[64]; /* full-bright RGB565 fallback */
static uint scanline_lut_dim_mode = (uint)SCANLINE_RGB565_DIM; /* which mode intensity tables hold */
/* Dim + Luma dim lines: per-RGB222-index doubled TMDS symbols (B/G/R), rebuilt on
 * intensity. Dim: identity8 * level/100. Luma: luma-aware scale in RGB888 then
 * tmds_table[v>>2]. Shared 768 B BSS (one mode active at a time).
 * (fullres tmds_setup_palette24 + tmds_encode_palette_data is SYMBOLS_PER_WORD==1 layout.) */
#if DVI_SYMBOLS_PER_WORD == 2
static uint32_t dim_pal24_tmds_b[64];
static uint32_t dim_pal24_tmds_g[64];
static uint32_t dim_pal24_tmds_r[64];
static const uint32_t tmds_sym_6bit[64] = {
#include "libdvi/tmds_table.h"
};
#endif
/* Blend: 4x4 per-channel tables (not 64x64 RGB565). Reclaims 8 KiB BSS so
 * FatFS sector scratch + DVI_N_TMDS_BUFFERS=6 still fit after screenshot .text.
 * Intensity lerps expanded RGB565 from the current pixel (0)
 * to a 50/50 mix with the next line (100). */
static uint8_t blend_rr[4][4];
static uint8_t blend_gg[4][4];
static uint8_t blend_bb[4][4];
/* Solid dim: precomputed 8-bit gray TMDS symbol + RGB222 flat pix for OSD rows.
 * Rebuilt on intensity change (not per line). Intensity=effect (100% black .. 0% white).
 * 11 OSD steps (0,10,...,100); BSS: one symbol word (+ flat pix). */
#if DVI_SYMBOLS_PER_WORD == 2
static uint32_t solid_dim_tmds_sym;
#endif
static uint8_t solid_dim_rgb222_flat;
static uint scanline_intensity_pct = 50u; /* 0..100 in 10% steps; default matches old hard 50% */
static struct dvi_inst *dim_job_inst;
static uint32_t *dim_tmdsbuf;
static volatile uint32_t dim_job_pending;
static volatile uint32_t dim_job_done;
static volatile uint32_t dim_job_id;
static volatile uint32_t dim_line_index;
/* Next-line RGB222 for Blend; set with dim job (NULL = clamp to self). */
static const uint8_t *dim_pix_next;
static volatile uint32_t scanline_mode;
volatile uint32_t dvi_pause_req;

/* empty_scanline_tmds is the library underrun pattern (blue, green, red). */
#if DVI_SYMBOLS_PER_WORD == 2
#define DVI_TMDS_SYM_BLACK 0x7fd00u /* 0x00, 0x00 */
#define DVI_TMDS_SYM_FULL  0xbfa01u /* 0xfc, 0xfc */
extern uint32_t empty_scanline_tmds[3];

void dvi_set_underrun_rgb(uint8_t r, uint8_t g, uint8_t b)
{
	empty_scanline_tmds[0] = b ? DVI_TMDS_SYM_FULL : DVI_TMDS_SYM_BLACK;
	empty_scanline_tmds[1] = g ? DVI_TMDS_SYM_FULL : DVI_TMDS_SYM_BLACK;
	empty_scanline_tmds[2] = r ? DVI_TMDS_SYM_FULL : DVI_TMDS_SYM_BLACK;
}
#else
extern uint32_t empty_scanline_tmds[6];

void dvi_set_underrun_rgb(uint8_t r, uint8_t g, uint8_t b)
{
	static const uint32_t black_pair[2] = { 0x100u, 0x1ffu };
	static const uint32_t full_pair[2]  = { 0x201u, 0x2feu };
	const uint32_t *bp = b ? full_pair : black_pair;
	const uint32_t *gp = g ? full_pair : black_pair;
	const uint32_t *rp = r ? full_pair : black_pair;
	empty_scanline_tmds[0] = bp[0]; empty_scanline_tmds[1] = bp[1];
	empty_scanline_tmds[2] = gp[0]; empty_scanline_tmds[3] = gp[1];
	empty_scanline_tmds[4] = rp[0]; empty_scanline_tmds[5] = rp[1];
}
#endif


/* Underrun OSD: "Saving..." over solid fill during FatFS dump.
 * Library empty_scanline_tmds is a 1-word ring (no y awareness), so badge
 * rows that miss encode are wiped to solid colour. When armed, the DMA IRQ
 * blits a precomputed identity-TMDS strip onto a black ping-pong line for the
 * glyph band (STATUS_OSD_Y + PAD_Y .. + FONT_H). Keeps black underrun elsewhere.
 * ~15.4 KiB BSS (8x80x3 strips + 2 full lines); leaves DVI_N_TMDS_BUFFERS=6.
 * MD never arms this (no FatFS dump). The strips stay out of that link so the
 * 24 bpp frame still leaves a heap for dvi_init's TMDS buffers.
 */
#define UR_OSD_STRIP_W    80u
#define UR_OSD_ROWS       ((uint)BOOT_LOGO_FONT_H)
#define UR_OSD_FB_Y0      ((uint)(STATUS_OSD_Y + BOOT_LOGO_PAD_Y))
#define UR_OSD_DST_X      ((uint)(BOOT_LOGO_MARGIN_X + BOOT_LOGO_PAD_X))
#define UR_OSD_WORDS_CH   320u
#define UR_OSD_LINE_WORDS (UR_OSD_WORDS_CH * 3u)

#if !CONSOLE_MD
static uint32_t ur_osd_strip[UR_OSD_ROWS][UR_OSD_STRIP_W * 3u] __attribute__((aligned(8)));
static uint32_t ur_osd_ping[2][UR_OSD_LINE_WORDS] __attribute__((aligned(8)));
static volatile uint32_t ur_osd_armed;
static uint8_t ur_osd_ping_sel;
#endif

#if !CONSOLE_MD
static void ur_osd_fill_line_solid(uint32_t *dst)
{
#if DVI_SYMBOLS_PER_WORD == 2
	uint32_t b = empty_scanline_tmds[0];
	uint32_t g = empty_scanline_tmds[1];
	uint32_t r = empty_scanline_tmds[2];
	uint32_t *db = dst;
	uint32_t *dg = dst + UR_OSD_WORDS_CH;
	uint32_t *dr = dst + 2u * UR_OSD_WORDS_CH;
	for (uint i = 0; i < UR_OSD_WORDS_CH; i++) {
		db[i] = b;
		dg[i] = g;
		dr[i] = r;
	}
#else
	(void)dst;
#endif
}

static void ur_osd_draw_text_row(uint8_t *line, uint glyph_row, const char *text)
{
	memset(line, PIX6_LOGO_BG, (size_t)pixels_in_scanline);
	uint x = UR_OSD_DST_X;
	for (const char *p = text; *p; p++) {
		if (x + (uint)BOOT_LOGO_FONT_W > UR_OSD_DST_X + UR_OSD_STRIP_W) {
			break;
		}
		if (x + (uint)BOOT_LOGO_FONT_W > (uint)pixels_in_scanline) {
			break;
		}
		const uint8_t *rows = petscii_glyph_rows(*p);
		if (rows) {
			uint8_t bits = rows[glyph_row];
			const int msb = BOOT_LOGO_FONT_W - 1;
			for (int col = 0; col < BOOT_LOGO_FONT_W; col++) {
				if (bits & (uint8_t)(1u << (msb - col))) {
					line[x + (uint)col] = PIX6_WHITE;
				}
			}
		}
		x += (uint)BOOT_LOGO_ADVANCE;
	}
}
#endif

/* Off-mode identity: 2-bit channel -> 8-bit bit-replicate then TMDS table.
 * 00->0x00, 01->0x55, 10->0xAA, 11->0xFF. tmds_table is 6-bit (level~idx<<2),
 * so symbols are tmds_table[v>>2]. Matches DVI_TMDS_SYM_BLACK / _FULL endpoints.
 */
/* 8-bit identity ramp (bit-replicate): used as the semantic source for the
 * TMDS symbol LUT below (tmds_table[v >> 2] with DVI_SYMBOLS_PER_WORD==2). */
#define RGB222_IDENTITY8_0 0x00u
#define RGB222_IDENTITY8_1 0x55u
#define RGB222_IDENTITY8_2 0xAAu
#define RGB222_IDENTITY8_3 0xFFu
#if DVI_SYMBOLS_PER_WORD == 2
static const uint32_t tmds_sym_identity[4] = {
	0x7fd00u, /* RGB222_IDENTITY8_0 -> tmds_table[0x00>>2] */
	0x4cdccu, /* RGB222_IDENTITY8_1 -> tmds_table[0x55>>2] */
	0x59d98u, /* RGB222_IDENTITY8_2 -> tmds_table[0xAA>>2] */
	0xbfa01u, /* RGB222_IDENTITY8_3 -> tmds_table[0xFF>>2] == DVI_TMDS_SYM_FULL */
};
_Static_assert(RGB222_IDENTITY8_0 == 0x00u && RGB222_IDENTITY8_3 == 0xFFu, "identity endpoints");
#endif
_Static_assert(BOOT_LOGO_MARGIN_X + BOOT_LOGO_PNG_MAX_W <= pixels_in_scanline,
	"logo span fits in a scanline");

/* One RGB222 pixel -> three doubled TMDS words. Locals stay in registers. */
#define TMDS_IDENTITY_PUT(db, dg, dr, v) \
	do { \
		uint _tv = (uint)(v); \
		*(db)++ = tmds_sym_identity[_tv & 3u]; \
		*(dg)++ = tmds_sym_identity[(_tv >> 2) & 3u]; \
		*(dr)++ = tmds_sym_identity[(_tv >> 4) & 3u]; \
	} while (0)

#define TMDS_IDENTITY_SPAN(db, dg, dr, p, end) \
	do { \
		const uint8_t *_p = (p); \
		const uint8_t *_e = (end); \
		while (_p != _e) { \
			TMDS_IDENTITY_PUT(db, dg, dr, *_p++); \
		} \
	} while (0)

/* Identity / 24-bit replicate. Off bright+dim, Solid bright, Dim bright.
 * force_inline: body in the caller's RAM section. */
static __force_inline void dvi_tmds_encode_rgb222_identity(uint32_t *tmdsbuf, uint pixwidth, const uint8_t *pix)
{
#if DVI_SYMBOLS_PER_WORD == 2
	uint words_per_channel = pixwidth / DVI_SYMBOLS_PER_WORD;
	uint32_t *dst_b = tmdsbuf;
	uint32_t *dst_g = tmdsbuf + words_per_channel;
	uint32_t *dst_r = tmdsbuf + 2u * words_per_channel;
	TMDS_IDENTITY_SPAN(dst_b, dst_g, dst_r, pix, pix + (uint)pixels_in_scanline);
#else
	(void)tmdsbuf; (void)pixwidth; (void)pix;
#endif
}

/* Bright and Off-dim logo row. Left and right are the plain span. The logo
 * width tests transparency and writes TMDS directly. No empty_scanline copy. */
static __force_inline void dvi_tmds_encode_rgb222_identity_logo(uint32_t *tmdsbuf, uint pixwidth,
	const uint8_t *pix, const uint8_t *logo, uint nlogo)
{
#if DVI_SYMBOLS_PER_WORD == 2
	uint words_per_channel = pixwidth / DVI_SYMBOLS_PER_WORD;
	uint32_t *dst_b = tmdsbuf;
	uint32_t *dst_g = tmdsbuf + words_per_channel;
	uint32_t *dst_r = tmdsbuf + 2u * words_per_channel;
	const uint8_t *mid = pix + (uint)BOOT_LOGO_MARGIN_X;
	const uint8_t *after = mid + nlogo;

	TMDS_IDENTITY_SPAN(dst_b, dst_g, dst_r, pix, mid);
	while (mid != after) {
		uint8_t s = *logo++;
		uint v = *mid++;
		if (s != BOOT_LOGO_TRANSPARENT) {
			v = s;
		}
		TMDS_IDENTITY_PUT(dst_b, dst_g, dst_r, v);
	}
	TMDS_IDENTITY_SPAN(dst_b, dst_g, dst_r, after, pix + (uint)pixels_in_scanline);
#else
	(void)tmdsbuf; (void)pixwidth; (void)pix; (void)logo; (void)nlogo;
#endif
}

/* Dim/Luma dim: RGB222 index -> precomputed RGB888-scaled TMDS (pixel-doubled words). */
static __force_inline void dvi_tmds_encode_rgb222_dim_pal24(uint32_t *tmdsbuf, uint pixwidth, const uint8_t *pix)
{
#if DVI_SYMBOLS_PER_WORD == 2
	uint words_per_channel = pixwidth / DVI_SYMBOLS_PER_WORD;
	uint32_t *dst_b = tmdsbuf;
	uint32_t *dst_g = tmdsbuf + words_per_channel;
	uint32_t *dst_r = tmdsbuf + 2u * words_per_channel;
	const uint8_t *p = pix;
	const uint8_t *end = pix + (uint)pixels_in_scanline;
	do {
		uint v = (*p++) & 63u;
		*dst_b++ = dim_pal24_tmds_b[v];
		*dst_g++ = dim_pal24_tmds_g[v];
		*dst_r++ = dim_pal24_tmds_r[v];
	} while (p != end);
#else
	(void)tmdsbuf; (void)pixwidth; (void)pix;
#endif
}

/* Menu badge is 2 colours after plate paint (PIX6_WHITE glyphs, PIX6_BLUE plate).
 * Precomputed identity TMDS channel triples. Dim/Luma dim keeps one-pass (core0).
 * Bright + Off dim: encode identity first, then stamp only the badge span —
 * full-line branched one-pass missed the line deadline (empty_scanline_tmds red). */
#if DVI_SYMBOLS_PER_WORD == 2
static const uint32_t osd_tmds_white_b = DVI_TMDS_SYM_FULL;
static const uint32_t osd_tmds_white_g = DVI_TMDS_SYM_FULL;
static const uint32_t osd_tmds_white_r = DVI_TMDS_SYM_FULL;
static const uint32_t osd_tmds_blue_b  = DVI_TMDS_SYM_FULL;
static const uint32_t osd_tmds_blue_g  = DVI_TMDS_SYM_BLACK;
static const uint32_t osd_tmds_blue_r  = DVI_TMDS_SYM_BLACK;
#endif

/* Dim/Luma dim + OSD: one pass. Game via dim_pal24; opaque badge span via 2-colour TMDS. */
static __force_inline void dvi_tmds_encode_rgb222_dim_pal24_osd(uint32_t *tmdsbuf, uint pixwidth,
	const uint8_t *pix, const uint8_t *badge_row, uint x0, uint lo, uint n)
{
#if DVI_SYMBOLS_PER_WORD == 2
	uint words_per_channel = pixwidth / DVI_SYMBOLS_PER_WORD;
	uint32_t *dst_b = tmdsbuf;
	uint32_t *dst_g = tmdsbuf + words_per_channel;
	uint32_t *dst_r = tmdsbuf + 2u * words_per_channel;
	uint span0 = x0 + lo;
	uint span1 = span0 + n;
	const uint8_t *badge = badge_row + lo;
	for (uint x = 0; x < (uint)pixels_in_scanline; x++) {
		if (n != 0u && x >= span0 && x < span1) {
			uint v = badge[x - span0] & 63u;
			if (v == (PIX6_WHITE & 63u)) {
				*dst_b++ = osd_tmds_white_b;
				*dst_g++ = osd_tmds_white_g;
				*dst_r++ = osd_tmds_white_r;
			} else {
				*dst_b++ = osd_tmds_blue_b;
				*dst_g++ = osd_tmds_blue_g;
				*dst_r++ = osd_tmds_blue_r;
			}
		} else {
			uint v = pix[x] & 63u;
			*dst_b++ = dim_pal24_tmds_b[v];
			*dst_g++ = dim_pal24_tmds_g[v];
			*dst_r++ = dim_pal24_tmds_r[v];
		}
	}
#else
	(void)tmdsbuf; (void)pixwidth; (void)pix;
	(void)badge_row; (void)x0; (void)lo; (void)n;
#endif
}

#if 0 /* stamp helpers: caused solid-red underrun; keep for later */
/* After plain identity encode: overwrite badge span with 2-colour TMDS only. */
static __force_inline void dvi_tmds_stamp_osd_span(uint32_t *tmdsbuf, uint pixwidth,
	const uint8_t *badge_row, uint x0, uint lo, uint n)
{
#if DVI_SYMBOLS_PER_WORD == 2
	if (n == 0u) {
		return;
	}
	uint words_per_channel = pixwidth / DVI_SYMBOLS_PER_WORD;
	uint off = x0 + lo;
	uint32_t *dst_b = tmdsbuf + off;
	uint32_t *dst_g = tmdsbuf + words_per_channel + off;
	uint32_t *dst_r = tmdsbuf + 2u * words_per_channel + off;
	const uint8_t *badge = badge_row + lo;
	for (uint i = 0; i < n; i++) {
		uint v = badge[i] & 63u;
		if (v == (PIX6_WHITE & 63u)) {
			dst_b[i] = osd_tmds_white_b;
			dst_g[i] = osd_tmds_white_g;
			dst_r[i] = osd_tmds_white_r;
		} else {
			dst_b[i] = osd_tmds_blue_b;
			dst_g[i] = osd_tmds_blue_g;
			dst_r[i] = osd_tmds_blue_r;
		}
	}
#else
	(void)tmdsbuf; (void)pixwidth; (void)badge_row; (void)x0; (void)lo; (void)n;
#endif
}

/* After plain identity encode: overwrite opaque logo pixels (RGB222 identity).
 * Span-only work; full-line branched identity_logo underran on bright. */
static __force_inline void dvi_tmds_stamp_logo_span(uint32_t *tmdsbuf, uint pixwidth,
	const uint8_t *logo_row, uint x0, uint n)
{
#if DVI_SYMBOLS_PER_WORD == 2
	if (n == 0u) {
		return;
	}
	uint words_per_channel = pixwidth / DVI_SYMBOLS_PER_WORD;
	uint32_t *dst_b = tmdsbuf + x0;
	uint32_t *dst_g = tmdsbuf + words_per_channel + x0;
	uint32_t *dst_r = tmdsbuf + 2u * words_per_channel + x0;
	for (uint i = 0; i < n; i++) {
		uint8_t lp = logo_row[i];
		if (lp == BOOT_LOGO_TRANSPARENT) {
			continue;
		}
		uint v = lp & 63u;
		dst_b[i] = tmds_sym_identity[v & 3u];
		dst_g[i] = tmds_sym_identity[(v >> 2) & 3u];
		dst_r[i] = tmds_sym_identity[(v >> 4) & 3u];
	}
#else
	(void)tmdsbuf; (void)pixwidth; (void)logo_row; (void)x0; (void)n;
#endif
}

#endif

#if !CONSOLE_MD
void dvi_sms_underrun_osd_arm(void)
{
#if DVI_SYMBOLS_PER_WORD == 2
	static const char msg[] = "Saving...";
	uint8_t line[320] __attribute__((aligned(8)));

	ur_osd_armed = 0;
	__dmb();

	for (uint row = 0; row < UR_OSD_ROWS; row++) {
		ur_osd_draw_text_row(line, row, msg);
		/* Encode into ping[0] scratch (too big for core0 stack). */
		dvi_tmds_encode_rgb222_identity(ur_osd_ping[0], 640u, line);
		for (uint ch = 0; ch < 3u; ch++) {
			memcpy(ur_osd_strip[row] + ch * UR_OSD_STRIP_W,
				ur_osd_ping[0] + ch * UR_OSD_WORDS_CH + UR_OSD_DST_X,
				UR_OSD_STRIP_W * sizeof(uint32_t));
		}
	}
	ur_osd_fill_line_solid(ur_osd_ping[0]);
	ur_osd_fill_line_solid(ur_osd_ping[1]);
	ur_osd_ping_sel = 0;
	__dmb();
	ur_osd_armed = 1;
	__dmb();
	printf("%s: armed Saving... underrun OSD (%u rows x %u px)\n",
		__func__, (unsigned)UR_OSD_ROWS, (unsigned)UR_OSD_STRIP_W);
#endif
}

void dvi_sms_underrun_osd_disarm(void)
{
	ur_osd_armed = 0;
	__dmb();
}

const uint32_t *__not_in_flash_func(dvi_sms_underrun_osd_tmds)(uint v_ctr)
{
#if DVI_SYMBOLS_PER_WORD == 2
	uint fb_y;
	uint row;
	uint8_t sel;
	uint32_t *dst;
	static uint ur_osd_cached_fb_y = 0xffffffffu;
	static uint8_t ur_osd_cached_sel;

	if (!ur_osd_armed) {
		ur_osd_cached_fb_y = 0xffffffffu;
		return NULL;
	}
	/* dual-core bright+dim => two TMDS lines per FB y (vertical_repeat==1). */
	fb_y = v_ctr >> 1;
	if (fb_y < UR_OSD_FB_Y0 || fb_y >= UR_OSD_FB_Y0 + UR_OSD_ROWS) {
		return NULL;
	}
	/* Reuse the composed ping for the dim twin of the same FB y (no second blit
	 * while DMA may still be reading that buffer). */
	if (fb_y == ur_osd_cached_fb_y) {
		return ur_osd_ping[ur_osd_cached_sel];
	}
	row = fb_y - UR_OSD_FB_Y0;
	sel = (uint8_t)(ur_osd_ping_sel ^ 1u);
	ur_osd_ping_sel = sel;
	dst = ur_osd_ping[sel];
	/* RAM word copy - avoid libc memcpy (may be XIP) inside DMA IRQ. */
	for (uint ch = 0; ch < 3u; ch++) {
		uint32_t *d = dst + ch * UR_OSD_WORDS_CH + UR_OSD_DST_X;
		const uint32_t *s = ur_osd_strip[row] + ch * UR_OSD_STRIP_W;
		for (uint i = 0; i < UR_OSD_STRIP_W; i++) {
			d[i] = s[i];
		}
	}
	ur_osd_cached_fb_y = fb_y;
	ur_osd_cached_sel = sel;
	return dst;
#else
	(void)v_ctr;
	return NULL;
#endif
}
#else
void dvi_sms_underrun_osd_arm(void)
{
}

void dvi_sms_underrun_osd_disarm(void)
{
}

const uint32_t *__not_in_flash_func(dvi_sms_underrun_osd_tmds)(uint v_ctr)
{
	(void)v_ctr;
	return NULL;
}
#endif


/* Luma/Blend bright: LUT RGB222->RGB332 then DVI_8BPP encode.
 * R/G: 2-bit channels expanded by bit replication into 3-bit RGB332 fields
 * (00->000, 01->010, 10->100, 11->111) => indices 0,2,4,7. B stays 2-bit
 * (DVI_8BPP_BLUE has no 3rd bit). Pack: (map[r]<<5)|(map[g]<<2)|b.
 * Kept so Dim/Luma bright lines share the same expand base as RGB565 dim LUTs.
 * n_pix differs per channel: leftshift loops need pixwidth/4, non-leftshift pixwidth/2.
 */
static void __dvi_func(dvi_rgb332_expand_line)(const uint8_t *pix, uint8_t *scratch)
{
	uint n = (uint)pixels_in_scanline;
	for (uint i = 0; i < n; i++) {
		scratch[i] = bright_rgb332_lut[pix[i]];
	}
}

static void __dvi_func(dvi_tmds_encode_rgb332)(uint32_t *tmdsbuf, uint pixwidth, const uint8_t *scratch)
{
	uint words_per_channel = pixwidth / DVI_SYMBOLS_PER_WORD;
	const uint32_t *scanbuf = (const uint32_t *)scratch;
	tmds_encode_data_channel_8bpp(scanbuf, tmdsbuf + 0 * words_per_channel, pixwidth / 4u, DVI_8BPP_BLUE_MSB,  DVI_8BPP_BLUE_LSB );
	tmds_encode_data_channel_8bpp(scanbuf, tmdsbuf + 1 * words_per_channel, pixwidth / 4u, DVI_8BPP_GREEN_MSB, DVI_8BPP_GREEN_LSB);
	tmds_encode_data_channel_8bpp(scanbuf, tmdsbuf + 2 * words_per_channel, pixwidth / 2u, DVI_8BPP_RED_MSB,   DVI_8BPP_RED_LSB  );
}

static void __dvi_func(dvi_encode_rgb332_lut_into)(const uint8_t *pix, uint32_t *tmdsbuf, uint pixwidth, uint8_t *scratch)
{
	dvi_rgb332_expand_line(pix, scratch);
	dvi_tmds_encode_rgb332(tmdsbuf, pixwidth, scratch);
}

/* RGB565 in uint16 (all 16bpp dim LUT modes): R[15:11] G[10:5] B[4:0].
 * Matches libdvi DVI_16BPP_* defaults (up to 6 bits/channel for TMDS). */
#define SMS_RGB565_RED_MSB   DVI_16BPP_RED_MSB
#define SMS_RGB565_RED_LSB   DVI_16BPP_RED_LSB
#define SMS_RGB565_GREEN_MSB DVI_16BPP_GREEN_MSB
#define SMS_RGB565_GREEN_LSB DVI_16BPP_GREEN_LSB
#define SMS_RGB565_BLUE_MSB  DVI_16BPP_BLUE_MSB
#define SMS_RGB565_BLUE_LSB  DVI_16BPP_BLUE_LSB

static inline uint16_t pack_rgb565(uint r5, uint g6, uint b5)
{
	return (uint16_t)(((r5 & 31u) << 11) | ((g6 & 63u) << 5) | (b5 & 31u));
}

static void __dvi_func(dvi_tmds_encode_line16)(uint32_t *tmdsbuf, uint pixwidth, const uint16_t *line16)
{
	/* line16 RGB565; shared 16-bit TMDS for all 16bpp dim LUT modes. */
	uint words_per_channel = pixwidth / DVI_SYMBOLS_PER_WORD;
	uint n_pix = pixwidth / 2u;
	const uint32_t *pixbuf = (const uint32_t *)line16;
	tmds_encode_data_channel_16bpp(pixbuf, tmdsbuf + 0 * words_per_channel, n_pix, SMS_RGB565_BLUE_MSB,  SMS_RGB565_BLUE_LSB );
	tmds_encode_data_channel_16bpp(pixbuf, tmdsbuf + 1 * words_per_channel, n_pix, SMS_RGB565_GREEN_MSB, SMS_RGB565_GREEN_LSB);
	tmds_encode_data_channel_16bpp(pixbuf, tmdsbuf + 2 * words_per_channel, n_pix, SMS_RGB565_RED_MSB,   SMS_RGB565_RED_LSB  );
}

static inline void fill_line16_from_lut(uint16_t *dst, const uint8_t *pix, const uint16_t *lut, uint n)
{
	for (uint i = 0; i < n; i++) {
		dst[i] = lut[pix[i]];
	}
}

static inline void fill_line16_blend(
	uint16_t *dst, const uint8_t *pix, const uint8_t *nbr)
{
	const uint8_t *end = pix + (uint)pixels_in_scanline;
	do {
		uint a = *pix++;
		uint b = *nbr++;
		*dst++ = pack_rgb565(
			blend_rr[(a >> 4) & 3u][(b >> 4) & 3u],
			blend_gg[(a >> 2) & 3u][(b >> 2) & 3u],
			blend_bb[a & 3u][b & 3u]);
	} while (pix != end);
}

/* Solid flat: intensity 100% -> black, 0% -> white across 11 OSD steps
 * (0,10,...,100). Dim fill uses an 8-bit gray via tmds_table[g>>2] so each
 * step is visually distinct (not collapsed to identity 00/55/AA/FF).
 * OSD badge rows still approximate the flat with nearest RGB222 identity. */
#if DVI_SYMBOLS_PER_WORD == 2
/* Indexed by intensity_step = pct/10 (0=no dim .. 10=black). Values are
 * tmds_table[grey8>>2] for grey8 = ((10-step)*255)/10. */
static const uint32_t solid_dim_tmds_by_step[11] = {
	0xbfa01u, /* 0%:  0xFF */
	0xbda09u, /* 10%: 0xE5 */
	0xbba11u, /* 20%: 0xCC */
	0x5bd90u, /* 30%: 0xB2 */
	0x5dd88u, /* 40%: 0x99 */
	0x9fa81u, /* 50%: 0x7F */
	0x48ddcu, /* 60%: 0x66 */
	0x4edc4u, /* 70%: 0x4C */
	0x7bd10u, /* 80%: 0x33 */
	0x7dd08u, /* 90%: 0x19 */
	0x7fd00u, /* 100%:0x00 */
};
#endif

static void scanline_update_flat(void)
{
	uint pct = scanline_intensity_pct;
	if (pct > 100u) {
		pct = 100u;
	}
	/* Already snapped to 10% by clamp_snap_intensity_pct; re-snap for safety. */
	uint step = pct / 10u;
	if (step > 10u) {
		step = 10u;
	}
	uint grey8 = ((10u - step) * 255u) / 10u;
	/* Nearest identity 2-bit for OSD composite path only. */
	uint lv = (3u * grey8 + 127u) / 255u;
	if (lv > 3u) {
		lv = 3u;
	}
	solid_dim_rgb222_flat = (uint8_t)((lv << 4) | (lv << 2) | lv);
#if DVI_SYMBOLS_PER_WORD == 2
	solid_dim_tmds_sym = solid_dim_tmds_by_step[step];
#endif
}

/* Fill a dim TMDS buffer with the cached Solid gray symbol (B=G=R).
 * Same pattern as ur_osd_fill_line_solid / library empty_scanline_tmds ring. */
static void __dvi_func(solid_dim_fill_tmds)(uint32_t *dst, uint pixwidth)
{
#if DVI_SYMBOLS_PER_WORD == 2
	uint words = pixwidth / DVI_SYMBOLS_PER_WORD;
	uint32_t s = solid_dim_tmds_sym;
	uint32_t *db = dst;
	uint32_t *dg = dst + words;
	uint32_t *dr = dst + 2u * words;
	for (uint i = 0; i < words; i++) {
		db[i] = s;
		dg[i] = s;
		dr[i] = s;
	}
#else
	(void)dst; (void)pixwidth;
#endif
}

/* Same expand2to3 as bright_rgb332_lut: R/G {0,2,4,7}, B raw 2-bit.
 * RGB565 base matches Dim/Luma: R5 = map<<2 (0,8,16,28), G6 = map<<3 (0,16,32,56),
 * B5 = b<<3 (0,8,16,24).
 */
static const uint8_t rgb332_expand2to3[4] = { 0u, 2u, 4u, 7u };

static inline uint16_t rgb565_from_rgb222(uint r2, uint g2, uint b2)
{
	uint r5 = (uint)rgb332_expand2to3[r2 & 3u] << 2; /* 0,8,16,28 */
	uint g6 = (uint)rgb332_expand2to3[g2 & 3u] << 3; /* 0,16,32,56 */
	uint b5 = (b2 & 3u) << 3;                         /* 0,8,16,24 */
	return pack_rgb565(r5, g6, b5);
}

/* Build 4x4 channel tables only (48 bytes). The /200 stays here so the
 * per-pixel fill avoids divides. Channel = (cur*(200-pct)+next*pct)/200.
 * Intensity 0 is the current pixel; 100 is 50/50 with the next line. */
static void scanline_rebuild_blend_lut(void)
{
	uint pct = scanline_intensity_pct;
	if (pct > 100u) {
		pct = 100u;
	}
	uint cur_w = 200u - pct;
	uint8_t rr[4][4];
	uint8_t gg[4][4];
	uint8_t bln[4][4];

	for (uint ca = 0; ca < 4u; ca++) {
		uint full_a_r = (uint)rgb332_expand2to3[ca] << 2u; /* 0,8,16,28 */
		uint full_a_g = (uint)rgb332_expand2to3[ca] << 3u; /* 0,16,32,56 */
		uint full_a_b = ca << 3u;                            /* 0,8,16,24 */
		for (uint cb = 0; cb < 4u; cb++) {
			uint full_b_r = (uint)rgb332_expand2to3[cb] << 2u;
			uint full_b_g = (uint)rgb332_expand2to3[cb] << 3u;
			uint full_b_b = cb << 3u;
			rr[ca][cb] = (uint8_t)((full_a_r * cur_w + full_b_r * pct) / 200u);
			gg[ca][cb] = (uint8_t)((full_a_g * cur_w + full_b_g * pct) / 200u);
			bln[ca][cb] = (uint8_t)((full_a_b * cur_w + full_b_b * pct) / 200u);
		}
	}
	for (uint ca = 0; ca < 4u; ca++) {
		for (uint cb = 0; cb < 4u; cb++) {
			blend_rr[ca][cb] = rr[ca][cb];
			blend_gg[ca][cb] = gg[ca][cb];
			blend_bb[ca][cb] = bln[ca][cb];
		}
	}
}

/* Dim mode: scale each RGB222 colour in identity RGB888 space, then map to
 * pixel-doubled TMDS via tmds_table[v>>2]. Rebuilt on intensity / mode change. */
static void scanline_rebuild_dim_pal24(void)
{
#if DVI_SYMBOLS_PER_WORD == 2
	uint pct = scanline_intensity_pct;
	if (pct > 100u) {
		pct = 100u;
	}
	uint level = 100u - pct; /* intensity=effect => 100% darkest */
	static const uint8_t id8[4] = {
		RGB222_IDENTITY8_0, RGB222_IDENTITY8_1, RGB222_IDENTITY8_2, RGB222_IDENTITY8_3
	};
	for (uint p = 0; p < 64u; p++) {
		uint r2 = (p >> 4) & 3u;
		uint g2 = (p >> 2) & 3u;
		uint b2 = p & 3u;
		uint r8 = ((uint)id8[r2] * level) / 100u;
		uint g8 = ((uint)id8[g2] * level) / 100u;
		uint b8 = ((uint)id8[b2] * level) / 100u;
		if (r8 > 255u) r8 = 255u;
		if (g8 > 255u) g8 = 255u;
		if (b8 > 255u) b8 = 255u;
		dim_pal24_tmds_b[p] = tmds_sym_6bit[b8 >> 2];
		dim_pal24_tmds_g[p] = tmds_sym_6bit[g8 >> 2];
		dim_pal24_tmds_r[p] = tmds_sym_6bit[r8 >> 2];
	}
#endif
}

/* Luma mode: same shared pal24 tables, but scale by luma (2R+5G+B) in identity
 * RGB888 so hue is preserved while intensity dims — no RGB565 stage. */
static void scanline_rebuild_luma_pal24(void)
{
#if DVI_SYMBOLS_PER_WORD == 2
	uint pct = scanline_intensity_pct;
	if (pct > 100u) {
		pct = 100u;
	}
	uint level = 100u - pct; /* intensity=effect => 100% darkest */
	static const uint8_t id8[4] = {
		RGB222_IDENTITY8_0, RGB222_IDENTITY8_1, RGB222_IDENTITY8_2, RGB222_IDENTITY8_3
	};
	for (uint p = 0; p < 64u; p++) {
		uint r2 = (p >> 4) & 3u;
		uint g2 = (p >> 2) & 3u;
		uint b2 = p & 3u;
		uint r8 = id8[r2];
		uint g8 = id8[g2];
		uint b8 = id8[b2];
		/* Same 2R+5G+B balance as the old RGB565 luma LUT, on 8-bit identity. */
		uint y = 2u * r8 + 5u * g8 + b8;
		uint rd = 0, gd = 0, bd = 0;
		if (y != 0u) {
			uint yd = (y * level) / 100u;
			rd = (r8 * yd + y / 2u) / y;
			gd = (g8 * yd + y / 2u) / y;
			bd = (b8 * yd + y / 2u) / y;
			if (rd > 255u) rd = 255u;
			if (gd > 255u) gd = 255u;
			if (bd > 255u) bd = 255u;
		}
		dim_pal24_tmds_b[p] = tmds_sym_6bit[bd >> 2];
		dim_pal24_tmds_g[p] = tmds_sym_6bit[gd >> 2];
		dim_pal24_tmds_r[p] = tmds_sym_6bit[rd >> 2];
	}
#endif
}

/* Rebuild intensity-dependent dim tables for the active mode only. */
static void scanline_rebuild_intensity_luts(void)
{
	uint mode = scanline_lut_dim_mode;
	if (mode == (uint)SCANLINE_BLEND) {
		scanline_rebuild_blend_lut();
		return;
	}
	if (mode == (uint)SCANLINE_RGB565_DIM) {
		scanline_rebuild_dim_pal24();
		return;
	}
	if (mode == (uint)SCANLINE_RGB565_LUMA) {
		scanline_rebuild_luma_pal24();
		return;
	}
	/* Off/Solid: leave pal24/blend tables untouched. */
}

static void dvi_sms_ensure_luts(void);

void dvi_scanline_mode_changed(uint mode)
{
	scanline_lut_dim_mode = mode;
	if (mode == (uint)SCANLINE_RGB565_DIM
	    || mode == (uint)SCANLINE_RGB565_LUMA
	    || mode == (uint)SCANLINE_BLEND) {
		scanline_rebuild_intensity_luts();
	}
}

void dvi_set_scanline(struct dvi_inst *inst, uint32_t mode)
{
	(void)inst;
	dvi_sms_ensure_luts();
	scanline_mode = mode;
	dvi_scanline_mode_changed(mode);
}

void dvi_set_scanline_live(struct dvi_inst *inst, uint32_t mode)
{
	(void)inst;
	scanline_mode = mode;
}

uint32_t dvi_get_scanline_mode(void)
{
	return scanline_mode;
}

static void scanline_rebuild_static_luts(void)
{
	/* Non-Off bright RGB332 + RGB565 Off-fallback: intensity-independent; once at init.
	 * Scanline Off video path uses tmds_sym_identity (00/55/AA/FF), not these.
	 * Bit-replicate 2->3 for R/G into rrrgggbb; B remains 2-bit (no 3rd bit). */
	for (uint p = 0; p < 64u; p++) {
		uint r = (p >> 4) & 3u;
		uint g = (p >> 2) & 3u;
		uint b = p & 3u;
		/* RGB565 fallback / OSD stamp base = same expand as legacy Dim/Luma at level 100. */
		scanline_lut16_off[p] = rgb565_from_rgb222(r, g, b);
		bright_rgb332_lut[p] = (uint8_t)((rgb332_expand2to3[r] << 5) |
			(rgb332_expand2to3[g] << 2) | b);
	}
}

static void scanline_lut_init(void)
{
	/* Full cold init: static tables + flat + intensity LUTs.
	 * Blend table uses the default pct; set_scanline rebuilds it if mode is Blend. */
	scanline_rebuild_static_luts();
	scanline_update_flat();
	scanline_rebuild_blend_lut();
	scanline_rebuild_intensity_luts();
}

static void dvi_sms_ensure_luts(void)
{
	static uint8_t ready;
	if (ready) {
		return;
	}
	ready = 1;
	scanline_lut_init();
}

static uint clamp_snap_intensity_pct(uint pct)
{
	if (pct > 100u) {
		pct = 100u;
	}
	/* Snap to 10% steps (0,10,...,100). */
	return (pct / 10u) * 10u;
}

void dvi_set_scanline_intensity(uint pct)
{
	dvi_sms_ensure_luts();
	scanline_intensity_pct = clamp_snap_intensity_pct(pct);
	scanline_update_flat();
	scanline_rebuild_intensity_luts();
}

void dvi_set_scanline_intensity_live(uint pct)
{
	/* Menu L/R hotspot: pct + Solid gray TMDS symbol (11-step). Dim/Luma pal24 deferred. */
	scanline_intensity_pct = clamp_snap_intensity_pct(pct);
	scanline_update_flat();
}

void dvi_rebuild_scanline_intensity_luts(void)
{
	scanline_rebuild_intensity_luts();
}

uint dvi_get_scanline_intensity(void)
{
	return scanline_intensity_pct;
}

/* Menu span for this source line: opaque chamfer inset. */
static bool __dvi_func(dim_osd_span)(uint16_t y, uint16_t *row, uint16_t *x0,
	uint16_t *lo, uint16_t *n)
{
	const uint width = (uint)pixels_in_scanline;
	uint16_t r;
	uint16_t origin;
	uint16_t inset;
	uint16_t count;

	if (!menu_osd_active) {
		return false;
	}
	if (y < (uint16_t)STATUS_OSD_Y) {
		return false;
	}
	r = (uint16_t)(y - (uint16_t)STATUS_OSD_Y);
	if (r >= (uint16_t)BOOT_LOGO_BADGE_H) {
		return false;
	}
	origin = (uint16_t)BOOT_LOGO_MARGIN_X;
	if ((uint)origin >= width) {
		return false;
	}
	inset = menu_osd_chamfer_lo(r);
	count = (uint16_t)((uint)BOOT_LOGO_BADGE_W - (uint)inset);
	if (count <= inset) {
		return false;
	}
	count = (uint16_t)(count - inset);
	if ((uint)origin + (uint)inset + (uint)count > width) {
		if ((uint)origin + (uint)inset >= width) {
			return false;
		}
		count = (uint16_t)(width - (uint)origin - (uint)inset);
	}
	*row = r;
	*x0 = origin;
	*lo = inset;
	*n = count;
	return count != 0;
}

#if 0 /* unused while bright/Off skip logo overlay */
/* Boot logo span for one-pass identity encode (RGB222 RAM, transparent=0xff). */
static bool __dvi_func(boot_logo_span)(uint16_t y, const uint8_t **row_pix,
	uint16_t *x0, uint16_t *n)
{
	uint16_t r;
	uint16_t origin;
	uint16_t count;
	uint16_t lw;
	const uint8_t *src;
	const uint width = (uint)sms_pixel_width;

	if (!boot_logo_active) {
		return false;
	}
	if (y < (uint16_t)BOOT_LOGO_MARGIN_Y) {
		return false;
	}
	r = (uint16_t)(y - (uint16_t)BOOT_LOGO_MARGIN_Y);
	src = boot_logo_row(r, &lw);
	if (!src) {
		return false;
	}
	origin = (uint16_t)BOOT_LOGO_MARGIN_X;
	if ((uint)origin >= width) {
		return false;
	}
	count = lw;
	if ((uint)origin + (uint)count > width) {
		count = (uint16_t)(width - (uint)origin);
	}
	if (count == 0) {
		return false;
	}
	*row_pix = src;
	*x0 = origin;
	*n = count;
	return true;
}

#endif

/* Identity bright/dim overlays: encode then stamp span (see queue_line / poll_dim).
 */

static void __dvi_func(dim_osd_stamp_rgb565)(uint16_t *dst, uint16_t y)
{
	uint16_t row, x0, lo, n;
	const uint8_t *src;
	uint16_t *out;

	if (!dim_osd_span(y, &row, &x0, &lo, &n)) {
		return;
	}
	src = menu_badge[row] + lo;
	out = dst + x0 + lo;
	for (uint16_t i = 0; i < n; i++) {
		out[i] = scanline_lut16_off[src[i] & 63u];
	}
}

/* Stay a RAM function (called from main); __force_inline would pull body into flash TU. */
void __not_in_flash_func(dvi_poll_dim_encode)(uint8_t *scanbuf1)
{
	if (!dim_job_pending) {
		return;
	}

	/* Once per frame, on line 0 (above the logo). Not on the bright encode. */
	if (dim_line_index == 0u && boot_logo_active) {
		boot_logo_poll_deadline();
	}

	/* Claim dim TMDS buf BEFORE clearing pending. Blocking claim after clear
	 * deadlocks prefill when free is empty (core1 waits on dim_job_done). */
	uint32_t *buf = NULL;
	if (!queue_try_remove_u32(&dim_job_inst->q_tmds_free, &buf)) {
		return;
	}

	uint32_t mode = scanline_mode;
	uint8_t *line = scanbuf1 +
			(uint32_t)dim_line_index * (uint32_t)pixels_in_scanline;
	const uint8_t *pix = line;

	/* Dim: Off + Solid use identity TMDS; Dim/Luma dim = RGB888-scaled pal24 LUT
	 * (OSD rows: same pass + 2-colour white/blue TMDS); Blend still RGB565.
	 * Solid non-OSD: cached gray fill. Off dim logo: three-stretch identity. */
	uint32_t id = dim_job_id;
	dim_job_pending = 0;
	uint16_t vis_y = (uint16_t)dim_line_index;

	if (mode == (uint32_t)SCANLINE_OFF) {
		/* Off dim logo matches bright: three-stretch identity, no line copy.
		 * Menu rows still composite into encode_line8. */
		uint h_active = dim_job_inst->timing->h_active_pixels;
		const bool osd = menu_osd_active
			&& vis_y >= (uint16_t)STATUS_OSD_Y
			&& vis_y < (uint16_t)(STATUS_OSD_Y + BOOT_LOGO_BADGE_H);
		const uint8_t *logo_row = NULL;
		uint16_t logo_n = 0;
		if (!osd && boot_logo_active && vis_y >= (uint16_t)BOOT_LOGO_MARGIN_Y) {
			logo_row = boot_logo_row((uint16_t)(vis_y - (uint16_t)BOOT_LOGO_MARGIN_Y), &logo_n);
		}
		if (logo_row && logo_n != 0u) {
			dvi_tmds_encode_rgb222_identity_logo(buf, h_active, pix, logo_row, logo_n);
		} else if (osd) {
			memcpy(encode_line8, pix, pixels_in_scanline);
			status_osd_composite_scanline(encode_line8, vis_y, sms_pixel_width);
			dvi_tmds_encode_rgb222_identity(buf, h_active, encode_line8);
		} else {
			dvi_tmds_encode_rgb222_identity(buf, h_active, pix);
		}
	} else if (mode == (uint32_t)SCANLINE_SOLID) {
		/* Solid dim: precomputed gray TMDS fill (11-step); OSD rows re-encode with flat+badge. */
		uint h_active = dim_job_inst->timing->h_active_pixels;
		const bool osd = menu_osd_active
			&& vis_y >= (uint16_t)STATUS_OSD_Y
			&& vis_y < (uint16_t)(STATUS_OSD_Y + BOOT_LOGO_BADGE_H);
		if (osd) {
			memset(encode_line8, solid_dim_rgb222_flat, (size_t)pixels_in_scanline);
			status_osd_composite_scanline(encode_line8, vis_y, sms_pixel_width);
			dvi_tmds_encode_rgb222_identity(buf, h_active, encode_line8);
		} else {
			solid_dim_fill_tmds(buf, h_active);
		}
	} else if (mode == (uint32_t)SCANLINE_RGB565_DIM
	           || mode == (uint32_t)SCANLINE_RGB565_LUMA) {
		/* Dim/Luma dim: RGB222 -> precomputed RGB888/TMDS LUT (no RGB565).
		 * Tables rebuilt for the active mode (uniform vs luma-aware).
		 * OSD: one-pass 2-colour TMDS (white/blue) — not a post-encode stamp. */
		uint h_active = dim_job_inst->timing->h_active_pixels;
		uint16_t row, x0, lo, n;
		if (dim_osd_span(vis_y, &row, &x0, &lo, &n)) {
			dvi_tmds_encode_rgb222_dim_pal24_osd(buf, h_active, pix,
				menu_badge[row], (uint)x0, (uint)lo, (uint)n);
		} else {
			dvi_tmds_encode_rgb222_dim_pal24(buf, h_active, pix);
		}
	} else {
		/* Blend (and unknown fallback): RGB565 encode + post stamp. */
		if (mode == (uint32_t)SCANLINE_BLEND) {
			const uint8_t *nbr = dim_pix_next ? dim_pix_next : pix;
			fill_line16_blend(encode_line16, pix, nbr);
		} else {
			fill_line16_from_lut(encode_line16, pix, scanline_lut16_off, (uint)pixels_in_scanline);
		}
		dim_osd_stamp_rgb565(encode_line16, vis_y);
		dvi_tmds_encode_line16(buf, dim_job_inst->timing->h_active_pixels, encode_line16);
	}
	__dmb();
	if (id != dim_job_id) {
		queue_add_blocking_u32(&dim_job_inst->q_tmds_free, &buf);
		return;
	}
	dim_tmdsbuf = buf;
	__dmb();
	dim_job_done = 1;
}

static void __dvi_func(dvi_recycle_tmds_buffers)(struct dvi_inst *inst)
{
	uint32_t *buf;
	while (queue_try_remove_u32(&inst->q_tmds_valid, &buf)) {
		(void)queue_try_add_u32(&inst->q_tmds_free, &buf);
	}
	if (inst->tmds_buf_release[0]) {
		(void)queue_try_add_u32(&inst->q_tmds_free, &inst->tmds_buf_release[0]);
		inst->tmds_buf_release[0] = NULL;
	}
	if (inst->tmds_buf_release[1]) {
		(void)queue_try_add_u32(&inst->q_tmds_free, &inst->tmds_buf_release[1]);
		inst->tmds_buf_release[1] = NULL;
	}
	/* Pause can abort after dim_job_done but before q_tmds_valid add - reclaim
	 * or prefill deadlocks with DVI left stopped (permanent black HDMI). */
	if (dim_job_done && dim_tmdsbuf) {
		(void)queue_try_add_u32(&inst->q_tmds_free, &dim_tmdsbuf);
		dim_tmdsbuf = NULL;
	}
	dim_job_id++;
	__dmb();
	dim_job_pending = 0;
	dim_job_done = 0;
}


/* Logo/OSD RGB222 composite for bright (Off/Solid/Dim/Luma identity + Blend RGB332).
 * Called after dim_job_pending so the copy overlaps core 0's work.
 * Off dim composites the same way into encode_line8 (see dvi_poll_dim_encode). */
static const uint8_t *__dvi_func(bright_pix_overlay)(const uint8_t *pix, uint16_t y)
{
	const bool logo = boot_logo_active
		&& y >= (uint16_t)BOOT_LOGO_MARGIN_Y
		&& y < (uint16_t)(BOOT_LOGO_MARGIN_Y + BOOT_LOGO_PNG_MAX_H);
	const bool osd = menu_osd_active
		&& y >= (uint16_t)STATUS_OSD_Y
		&& y < (uint16_t)(STATUS_OSD_Y + BOOT_LOGO_BADGE_H);
	if (!logo && !osd) {
		return pix;
	}
	memcpy(empty_scanline, pix, pixels_in_scanline);
	if (logo) {
		boot_logo_composite_scanline(empty_scanline, y, sms_pixel_width);
	}
	if (osd) {
		status_osd_composite_scanline(empty_scanline, y, sms_pixel_width);
	}
	return empty_scanline;
}

static void __dvi_func(dvi_sms_queue_line)(struct dvi_inst *inst, const uint8_t *pix, const uint8_t *pix_next)
{
	/* Dual-core hybrid: Off bright+dim = RGB222 identity TMDS (24-bit replicate);
	 * Solid bright+dim = same identity path (dim = cached symbol fill / OSD encode);
	 * Dim/Luma bright = identity; Dim/Luma dim = RGB888-scaled pal24 TMDS LUT;
	 * Blend bright = RGB332-LUT/8bpp; Blend dim = LUT16/RGB565.
	 * Bright + Off dim: RGB222 logo/OSD composite then identity (menu OSD). */
	uint32_t *bright;

	if (dvi_pause_req == 1) {
		return;
	}

	dim_job_inst = inst;
	dim_pix_next = pix_next;

	bright = NULL;
	while (!queue_try_remove_u32(&inst->q_tmds_free, &bright)) {
		if (dvi_pause_req == 1) {
			return;
		}
		tight_loop_contents();
	}


	/* Claim bright TMDS buf BEFORE signaling core0. Old order set dim_job_pending
	 * first; core0 could steal the last free buf for dim while core1 still needed
	 * bright â€” permanent deadlock during prefill (no DMA recycle yet). */
	dim_job_done = 0;
	dim_job_id++;
	__dmb();
	dim_job_pending = 1;
	/* Off/Solid/Dim/Luma bright logo: three-stretch identity from the framebuffer.
	 * Menu rows and Blend still composite into empty_scanline, then encode.
	 * Splash expiry is polled once per frame on dim line 0. */
	{
		uint16_t vis_y = (uint16_t)dim_line_index;
		uint h_active = inst->timing->h_active_pixels;
		const bool identity = scanline_mode == (uint32_t)SCANLINE_OFF
		    || scanline_mode == (uint32_t)SCANLINE_SOLID
		    || scanline_mode == (uint32_t)SCANLINE_RGB565_DIM
		    || scanline_mode == (uint32_t)SCANLINE_RGB565_LUMA;
		const uint8_t *logo_row = NULL;
		uint16_t logo_n = 0;
		if (identity && boot_logo_active && vis_y >= (uint16_t)BOOT_LOGO_MARGIN_Y) {
			logo_row = boot_logo_row((uint16_t)(vis_y - (uint16_t)BOOT_LOGO_MARGIN_Y), &logo_n);
		}
		if (logo_row && logo_n != 0u) {
			dvi_tmds_encode_rgb222_identity_logo(bright, h_active, pix, logo_row, logo_n);
		} else {
			pix = bright_pix_overlay(pix, vis_y);
			if (identity) {
				dvi_tmds_encode_rgb222_identity(bright, h_active, pix);
			} else {
				dvi_encode_rgb332_lut_into(pix, bright, h_active, encode_line8);
			}
		}
	}
	if (dvi_pause_req == 1) {
		queue_try_add_u32(&inst->q_tmds_free, &bright);
		dim_job_id++;
		__dmb();
		dim_job_pending = 0;
		return;
	}
	while (!queue_try_add_u32(&inst->q_tmds_valid, &bright)) {
		if (dvi_pause_req == 1) {
			queue_try_add_u32(&inst->q_tmds_free, &bright);
			dim_job_id++;
			__dmb();
			dim_job_pending = 0;
			return;
		}
		tight_loop_contents();
	}

	while (!dim_job_done) {
		if (dvi_pause_req == 1) {
			dim_job_id++;
			__dmb();
			dim_job_pending = 0;
			return;
		}
		tight_loop_contents();
	}

	if (dvi_pause_req == 1) {
		if (dim_tmdsbuf) {
			(void)queue_try_add_u32(&inst->q_tmds_free, &dim_tmdsbuf);
			dim_tmdsbuf = NULL;
		}
		dim_job_done = 0;
		return;
	}
	while (!queue_try_add_u32(&inst->q_tmds_valid, &dim_tmdsbuf)) {
		if (dvi_pause_req == 1) {
			if (dim_tmdsbuf) {
				(void)queue_try_add_u32(&inst->q_tmds_free, &dim_tmdsbuf);
				dim_tmdsbuf = NULL;
			}
			dim_job_done = 0;
			return;
		}
		tight_loop_contents();
	}
}


/* After FatFS/XIP stalls: pause encode, recycle bright/dim queues, clear late
 * underrun backlog, prefill+start. Caller must pump dvi_poll_dim_encode while
 * waiting (core1 may be blocked on dim_job_done). Retries / re-clears late when
 * sticky. Returns true only if handshake completed and DVI is started.
 */

/* Core0 last-resort: stop DMA here, recycle, then ask core1 for a clean
 * pause/resume so prefill+start stays on core1 (dim encode needs core0 poll). */
static bool dvi_sms_core0_force_restart(struct dvi_inst *inst, uint8_t *fb)
{
	printf("%s: recover-v2 force (safe-stop + core1 relaunch)\n", __func__);
	/* Cancel any pause wait; core1 may be stuck inside dvi_stop/prefill/start. */
	dvi_pause_req = 0;
	__dmb();

	/* Always stop from core0 with timed abort (must not hang). */
	if (dvi_is_started(inst)) {
		dvi_stop(inst);
	} else {
		/* started=0 but lanes may still be live after a partial stop — force flag
		 * so dvi_stop runs its abort path anyway. */
		inst->dvi_started = true;
		__dmb();
		dvi_stop(inst);
	}
	dvi_recycle_tmds_buffers(inst);
	inst->late_scanline_ctr = 0;
	inst->tmds_buf_release[0] = NULL;
	inst->tmds_buf_release[1] = NULL;
	__dmb();

	/* Brief chance for a live core1 to notice cancel and resume itself. */
	uint32_t t0 = time_us_32();
	while ((uint32_t)(time_us_32() - t0) < 30000u) {
		dvi_poll_dim_encode(fb);
		tight_loop_contents();
	}
	if (dvi_is_started(inst) && dvi_pause_req == 0) {
		printf("%s: recover-v2 core1 self-revived started=1\n", __func__);
		return true;
	}

	/* Core1 is parked (typical: stuck in old abort busy-wait or prefill).
	 * Hard-reset and relaunch encode entry; IRQs re-enabled in core1_main. */
	printf("%s: recover-v2 multicore_reset_core1 + launch\n", __func__);
	dvi_pause_req = 0;
	__dmb();
	multicore_reset_core1();
	busy_wait_us(200);
	/* Queues/spinlocks: recycle again after reset (core1 held no lock in stop). */
	dvi_recycle_tmds_buffers(inst);
	inst->late_scanline_ctr = 0;
	inst->dvi_started = false;
	__dmb();
	multicore_launch_core1(core1_encode_reenter);

	t0 = time_us_32();
	while (!dvi_is_started(inst)) {
		dvi_poll_dim_encode(fb);
		if ((uint32_t)(time_us_32() - t0) > 2000000u) {
			printf("%s: recover-v2 relaunch timeout started=0 req=%lu\n",
				__func__, (unsigned long)dvi_pause_req);
			return false;
		}
		tight_loop_contents();
	}
	for (int i = 0; i < 32; i++) {
		dvi_poll_dim_encode(fb);
	}
	printf("%s: recover-v2 relaunch ok started=1 late=%u\n", __func__,
		(unsigned)inst->late_scanline_ctr);
	return true;
}

/* One pause/recycle/clear-late/prefill/resume cycle. */
static bool dvi_sms_recover_once(struct dvi_inst *inst, uint8_t *fb)
{
	printf("%s: pause encode to clear late=%u\n", __func__,
		(unsigned)inst->late_scanline_ctr);
	__dmb();
	/* Late ack from a prior timed-out cycle may already be req==2. */
	if (dvi_pause_req != 2) {
		dvi_pause_req = 1;
		__dmb();
	}

	uint32_t t0 = time_us_32();
	while (dvi_pause_req != 2) {
		dvi_poll_dim_encode(fb);
		if ((uint32_t)(time_us_32() - t0) > 1000000u) {
			printf("%s: pause ack timeout (req=%lu late=%u started=%d)\n",
				__func__, (unsigned long)dvi_pause_req,
				(unsigned)inst->late_scanline_ctr,
				dvi_is_started(inst) ? 1 : 0);
			return dvi_sms_core0_force_restart(inst, fb);
		}
		tight_loop_contents();
	}

	/* Ensure late is zero while DMA is stopped (pause path also clears). */
	inst->late_scanline_ctr = 0;
	__dmb();

	dvi_pause_req = 3;
	__dmb();
	t0 = time_us_32();
	while (dvi_pause_req != 0) {
		dvi_poll_dim_encode(fb);
		if ((uint32_t)(time_us_32() - t0) > 1000000u) {
			printf("%s: recover-v2 resume timeout (req=%lu started=%d)\n",
				__func__, (unsigned long)dvi_pause_req,
				dvi_is_started(inst) ? 1 : 0);
			return dvi_sms_core0_force_restart(inst, fb);
		}
		tight_loop_contents();
	}
	printf("%s: resume done late=%u req=%lu started=%d\n", __func__,
		(unsigned)inst->late_scanline_ctr,
		(unsigned long)dvi_pause_req,
		dvi_is_started(inst) ? 1 : 0);
	return dvi_pause_req == 0 && dvi_is_started(inst);
}

bool dvi_sms_recover_after_flash(struct dvi_inst *inst, uint8_t *fb)
{
	if (!inst || !fb) {
		return false;
	}

	printf("%s: recover-v2 enter late=%u started=%d req=%lu\n", __func__,
		(unsigned)inst->late_scanline_ctr,
		dvi_is_started(inst) ? 1 : 0,
		(unsigned long)dvi_pause_req);

	/* Disarm before pause/stop: IRQ strip blit + dma_list_active must not run
	 * across dvi_stop/start (left DMA pointing at ping after resume). */
	dvi_sms_underrun_osd_disarm();

	bool ok = dvi_sms_recover_once(inst, fb);
	if (!ok) {
		/* Second attempt: intermittent dead HDMI after dump often clears on
		 * a second pause/resume (same path the next screenshot used to "fix"). */
		printf("%s: retry recover after failed/timeout cycle\n", __func__);
		for (int i = 0; i < 8; i++) {
			dvi_poll_dim_encode(fb);
		}
		ok = dvi_sms_recover_once(inst, fb);
	}

	/* Brief post-resume pump; if late climbed again, one more clear cycle. */
	for (int i = 0; i < 64; i++) {
		dvi_poll_dim_encode(fb);
	}
	if (ok && inst->late_scanline_ctr != 0) {
		printf("%s: late=%u after resume - extra clear cycle\n", __func__,
			(unsigned)inst->late_scanline_ctr);
		ok = dvi_sms_recover_once(inst, fb);
		for (int i = 0; i < 32; i++) {
			dvi_poll_dim_encode(fb);
		}
	}

	if (!ok || !dvi_is_started(inst) || dvi_pause_req != 0) {
		printf("%s: still bad (ok=%d started=%d req=%lu) - last force\n",
			__func__, ok ? 1 : 0,
			dvi_is_started(inst) ? 1 : 0,
			(unsigned long)dvi_pause_req);
		ok = dvi_sms_core0_force_restart(inst, fb);
	}

	/* Do not report ok unless DVI is actually started with a clear handshake.
	 * Clearing req while started=1 (old hard nudge) left a dead screen. */
	ok = ok && dvi_is_started(inst) && (dvi_pause_req == 0);

	printf("%s: done ok=%d late=%u req=%lu started=%d\n", __func__,
		ok ? 1 : 0,
		(unsigned)inst->late_scanline_ctr,
		(unsigned long)dvi_pause_req,
		dvi_is_started(inst) ? 1 : 0);
	return ok;
}

void dvi_sms_prefill(struct dvi_inst *inst, uint8_t *fb, uint n_lines)
{
	dvi_sms_ensure_luts();
	for (uint y = 0; y < n_lines; y++) {
		const uint8_t *pix = fb + y * (uint)pixels_in_scanline;
		const uint8_t *pix_next = (y + 1u < (uint)sms_pixel_height)
			? fb + (y + 1u) * (uint)pixels_in_scanline
			: NULL;
		dim_line_index = y;
		dvi_sms_queue_line(inst, pix, pix_next);
	}
}

// FB: 320x240 RGB222 bytes; RGB565 uses encode_line16 scratch (full uint16 FB OOM).
void __dvi_func(dvi_scanbuf_main_12bpp_noqueue_sms)(struct dvi_inst *inst, uint8_t *scanbuf1)
{
	dvi_sms_ensure_luts();
	uint16_t y = 3; /* dvi_sms_prefill already queued lines 0..2 */
	uint8_t *curr_framebuffer = scanbuf1;
	uint8_t hpd_lost = 0;
	const uint16_t src_lines = sms_pixel_height;

	while (1) {
		/* Pause as soon as core0 asks -- do not wait for y==0 if we were blocked mid-frame. */
		if (dvi_pause_req == 1) {
			/* Ack FIRST so core0 cannot time out while dvi_stop/printf (XIP) runs.
			 * (dvi_stop previously hung via dma_channel_abort(mask); req stayed 1.) */
			dvi_pause_req = 2;
			__dmb();
			printf("%s: pause ack stop (req 1->2)\n", __func__);
			dvi_stop(inst);
			dvi_recycle_tmds_buffers(inst);
			/* DMA stopped: safe to drop late backlog so resume is not sticky-red. */
			inst->late_scanline_ctr = 0;
			__dmb();
			/* Wait only while still stopped. req!=2 means resume (3) or abort (0/1).
			 * Old while(req!=3) parked forever if core0 forced req=0 after a timeout. */
			while (dvi_pause_req == 2) {
				tight_loop_contents();
			}
			if (dvi_pause_req != 3) {
				printf("%s: pause cancelled (req=%lu) - reclaim+restart\n",
					__func__, (unsigned long)dvi_pause_req);
				dvi_recycle_tmds_buffers(inst);
				inst->late_scanline_ctr = 0;
				if (!dvi_is_started(inst)) {
					dvi_sms_prefill(inst, curr_framebuffer, 3);
					dvi_sms_start(inst);
				}
				hpd_lost = 0;
				__dmb();
				y = 3;
				/* req==1: top-of-loop re-enters pause for a fresh recover. */
				continue;
			}
			printf("%s: pause resume (req 3) prefill+start\n", __func__);
			dvi_sms_prefill(inst, curr_framebuffer, 3);
			dvi_sms_start(inst);
			/* Drop any late that arrived during the stop window before start. */
			inst->late_scanline_ctr = 0;
			/* dvi_stop can glitch HPD; do not count those frames toward exit. */
			hpd_lost = 0;
			__dmb();
			dvi_pause_req = 0;
			__dmb();
			printf("%s: pause clear (req=0) started=%d\n", __func__,
				dvi_is_started(inst) ? 1 : 0);
			y = 3;
			continue;
		}
		uint8_t *line = curr_framebuffer +
			(uint32_t)y * (uint32_t)pixels_in_scanline;
		const uint8_t *pix_next = ((uint32_t)y + 1u < (uint32_t)src_lines)
			? curr_framebuffer + ((uint32_t)y + 1u) * (uint32_t)pixels_in_scanline
			: NULL;

		dim_line_index = y;
		dvi_sms_queue_line(inst, line, pix_next);

		++y;
		if (y == src_lines) {
			y = 0;
			if (gpio_get(HPD_PIN)) {
				hpd_lost = 0;
			} else if (++hpd_lost >= 3) {
				return;
			}
		}
	}
}

void dvi_sms_start(struct dvi_inst *inst)
{
	/* Library dvi_start leaves timing_state where the IRQ stopped.
	 * Pause resume and HPD reconnect both need the frame to start over,
	 * with no leftover release-buffer pointers. */
	dvi_timing_state_init(&inst->timing_state);
	inst->tmds_buf_release[0] = NULL;
	inst->tmds_buf_release[1] = NULL;
	dvi_start(inst);
}

static data_packet_t spd_info_frame;
static uint8_t spd_ready;

void dvi_set_spd_info_frame(struct dvi_inst *inst, const char *vendor, const char *product, uint8_t sdi)
{
	(void)inst;
	set_SPD_info_frame(&spd_info_frame, vendor, product, sdi);
	spd_ready = 1;
}

bool __not_in_flash_func(dvi_sms_extra_data_packet)(struct dvi_inst *inst, data_packet_t *packet)
{
	if (!spd_ready) {
		set_SPD_info_frame(&spd_info_frame, "RGBlast", "RGBlast-SMS", 0x08);
		spd_ready = 1;
	}
	/* Library calls this only after front-porch lines 0 and 1 (AVI/audio/ACR). */
	if (inst->timing_state.v_ctr == 2) {
		*packet = spd_info_frame;
		return true;
	}
	return false;
}
