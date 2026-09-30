#include <stdio.h>
#include <string.h>

#include "hardware/gpio.h"
#include "hardware/sync.h"
#include "pico/platform.h"

#include "dvi_sms.h"
#include "libdvi/tmds_encode.h"
#include "main.h"

#define __dvi_func(f) __not_in_flash_func(f)

/* aligned(8): RGB332 expand uses an 8-pixel loop only when the source is 8-aligned. */
static uint8_t empty_scanline[320] __attribute__((aligned(8)));
/* Line scratch only (full 16-bit FB overflows RAM). Dim modes (Solid..Blend) use
 * encode_line16 (RGB565) on core0. Bright uses RGB222->RGB332 LUT then 8bpp encode.
 */
static uint16_t encode_line16[320] __attribute__((aligned(4)));
/* Bright: RGB222 -> RGB332 scratch (keeps FB as RGB222). Dim Off reuses encode_line16
 * as uint8 scratch (non-Off dim modes use encode_line16 as uint16; never concurrent). */
static uint8_t encode_line8[320] __attribute__((aligned(8)));
/* RGB222 index -> RGB332 byte for bright 8bpp encode (spare low bits of R/G for grades). */
static uint8_t bright_rgb332_lut[64];
/* All 16bpp dim LUT modes: RGB222 index -> uint16 RGB565 (R[15:11] G[10:5] B[4:0]).
 * RGB565 Dim/Luma scale in 5/6/5. Same pack/encode path. */
static uint16_t scanline_lut16_off[64]; /* full-bright RGB565 fallback */
/* Single intensity-dependent dim LUT (RGB565 Dim/Luma). Content rebuilt for active mode. */
static uint16_t scanline_lut_dim[64];
static uint scanline_lut_dim_mode = (uint)SCANLINE_RGB565_DIM; /* which mode scanline_lut_dim currently holds */
/* Blend: lut[cur][next] RGB565. Row stride is 128 bytes, so the fill is
 * scale-and-add rather than pack-with-OR. 64*64 uint16 = 8 KiB.
 * Intensity lerps expanded RGB565 from the current pixel (0)
 * to a 50/50 mix with the next line (100). */
static uint16_t scanline_blend_lut[64][64];
/* Solid: flat RGB565; intensity=effect (100% black .. 0% white). */
static uint16_t rgb565_scanline_flat;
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

/* Bright: LUT RGB222->RGB332 then DVI_8BPP encode.
 * R/G: 2-bit channels expanded by bit replication into 3-bit RGB332 fields
 * (00->000, 01->010, 10->100, 11->111) => indices 0,2,4,7. B stays 2-bit
 * (DVI_8BPP_BLUE has no 3rd bit). Pack: (map[r]<<5)|(map[g]<<2)|b.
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

static inline void fill_line16_const(uint16_t *dst, uint16_t rgb565, uint n)
{
	for (uint i = 0; i < n; i++) {
		dst[i] = rgb565;
	}
}

static inline void fill_line16_blend(
	uint16_t *dst, const uint8_t *pix, const uint8_t *nbr)
{
	const uint8_t *end = pix + (uint)pixels_in_scanline;
	do {
		uint a = *pix++;
		uint b = *nbr++;
		*dst++ = scanline_blend_lut[a][b];
	} while (pix != end);
}

/* Solid flat only: intensity 100% -> black, 70% -> mid grey, 0% -> white. */
static void scanline_update_flat(void)
{
	uint pct = scanline_intensity_pct;
	if (pct > 100u) {
		pct = 100u;
	}
	uint level = 100u - pct;
	uint flat5 = (31u * level + 50u) / 100u;
	uint flat6 = (63u * level + 50u) / 100u;
	if (flat5 > 31u) {
		flat5 = 31u;
	}
	if (flat6 > 63u) {
		flat6 = 63u;
	}
	rgb565_scanline_flat = pack_rgb565(flat5, flat6, flat5);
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

/* 16 channel pairs, then 4096 stores. The /200 stays in the 4x4 table so a
 * vblank rebuild does not run thousands of divides.
 * Channel = (cur * (200 - pct) + next * pct) / 200 in expanded RGB565.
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
	for (uint a = 0; a < 64u; a++) {
		uint ar = (a >> 4) & 3u;
		uint ag = (a >> 2) & 3u;
		uint ab = a & 3u;
		for (uint b = 0; b < 64u; b++) {
			uint br = (b >> 4) & 3u;
			uint bg = (b >> 2) & 3u;
			uint bb = b & 3u;
			scanline_blend_lut[a][b] = pack_rgb565(rr[ar][br], gg[ag][bg], bln[ab][bb]);
		}
	}
}

/* Rebuild intensity-dependent dim LUT for the active mode only (saves 3x64 uint16 BSS). */
static void scanline_rebuild_intensity_luts(void)
{
	uint pct = scanline_intensity_pct;
	if (pct > 100u) {
		pct = 100u;
	}
	/* Dim-line brightness level (legacy LUT scale): invert effect strength. */
	uint level = 100u - pct;
	uint mode = scanline_lut_dim_mode;
	if (mode == (uint)SCANLINE_BLEND) {
		scanline_rebuild_blend_lut();
		return;
	}
	/* Modes that do not use scanline_lut_dim: leave table untouched. */
	if (mode != (uint)SCANLINE_RGB565_DIM && mode != (uint)SCANLINE_RGB565_LUMA) {
		return;
	}

	for (uint p = 0; p < 64u; p++) {
		uint r = (p >> 4) & 3u;
		uint g = (p >> 2) & 3u;
		uint b = p & 3u;
		uint16_t out;

		if (mode == (uint)SCANLINE_RGB565_DIM) {
			/* RGB565 Dim: 5/6/5 channels, intensity=effect (100% darkest). */
			uint r5b = (uint)rgb332_expand2to3[r] << 2; /* 0,8,16,28 */
			uint g6b = (uint)rgb332_expand2to3[g] << 3; /* 0,16,32,56 */
			uint b5b = b << 3;                         /* 0,8,16,24 */
			uint rd = (r5b * level) / 100u;
			uint gd = (g6b * level) / 100u;
			uint bd = (b5b * level) / 100u;
			if (rd > 31u) rd = 31u;
			if (gd > 63u) gd = 63u;
			if (bd > 31u) bd = 31u;
			out = pack_rgb565(rd, gd, bd);
		} else { /* SCANLINE_RGB565_LUMA */
			uint r5b = (uint)rgb332_expand2to3[r] << 2;
			uint g6b = (uint)rgb332_expand2to3[g] << 3;
			uint b5b = b << 3;
			/* Luma weights on 5-bit-equivalent G (g6>>1) so 2R+5G+B stays balanced. */
			uint y5 = 2u * r5b + 5u * (g6b >> 1) + b5b;
			uint rd = 0, gd = 0, bd = 0;
			if (y5 != 0u) {
				uint y5d = (y5 * level) / 100u;
				rd = (r5b * y5d + y5 / 2u) / y5;
				gd = (g6b * y5d + y5 / 2u) / y5;
				bd = (b5b * y5d + y5 / 2u) / y5;
				if (rd > 31u) rd = 31u;
				if (gd > 63u) gd = 63u;
				if (bd > 31u) bd = 31u;
			}
			out = pack_rgb565(rd, gd, bd);
		}
		scanline_lut_dim[p] = out;
	}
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
	/* Off expand + bright RGB332 map: intensity-independent; once at init. */
	/* Bit-replicate 2->3 for R/G into rrrgggbb; B remains 2-bit (no 3rd bit). */
	for (uint p = 0; p < 64u; p++) {
		uint r = (p >> 4) & 3u;
		uint g = (p >> 2) & 3u;
		uint b = p & 3u;
		/* Off RGB565 = same expand base as Dim/Luma at level 100. */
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
	/* Menu L/R hotspot: pct + Solid flat only. Dim/Luma LUTs deferred. */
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

static void __dvi_func(dim_osd_stamp_rgb332)(uint8_t *dst, uint16_t y)
{
	uint16_t row, x0, lo, n;
	const uint8_t *src;
	uint8_t *out;

	if (!dim_osd_span(y, &row, &x0, &lo, &n)) {
		return;
	}
	src = menu_badge[row] + lo;
	out = dst + x0 + lo;
	for (uint16_t i = 0; i < n; i++) {
		out[i] = bright_rgb332_lut[src[i] & 63u];
	}
}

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

	/* Dim: Solid/RGB565 Dim/Luma/Blend share RGB565 -> 16-bit TMDS. Off uses RGB332/8bpp.
	 * The menu badge is stamped after the effect fill, over the badge span only,
	 * so the blend loop stays a straight lookup. Boot logo: Off also composites
	 * on dim (full logo bright+dim); any scanline mode keeps bright-only. */
	uint32_t id = dim_job_id;
	dim_job_pending = 0;
	uint16_t vis_y = (uint16_t)dim_line_index;

	if (mode == (uint32_t)SCANLINE_OFF) {
		/* Off: RGB332 LUT + 8bpp so TMDS matches bright. Stamp between expand and TMDS.
		 * Gate: boot logo on dim only when scanline Off (full bright+dim); other modes skip. */
		uint8_t *scratch = (uint8_t *)encode_line16;
		const uint8_t *src = pix;
		if (boot_logo_active
		    && vis_y >= (uint16_t)BOOT_LOGO_MARGIN_Y
		    && vis_y < (uint16_t)(BOOT_LOGO_MARGIN_Y + BOOT_LOGO_PNG_MAX_H)) {
			/* encode_line16 is 640B: second half RGB222 overlay, first half RGB332. */
			uint8_t *line222 = scratch + (uint)pixels_in_scanline;
			memcpy(line222, pix, (size_t)pixels_in_scanline);
			boot_logo_composite_scanline(line222, vis_y, sms_pixel_width);
			src = line222;
		}
		dvi_rgb332_expand_line(src, scratch);
		dim_osd_stamp_rgb332(scratch, vis_y);
		dvi_tmds_encode_rgb332(buf, dim_job_inst->timing->h_active_pixels, scratch);
	} else {
		if (mode == (uint32_t)SCANLINE_RGB565_DIM || mode == (uint32_t)SCANLINE_RGB565_LUMA) {
			/* Never rebuild LUTs mid-active (menu L/R). Stale table for <=1 frame
			 * until vblank dvi_rebuild_scanline_intensity_luts / mode_changed. */
			fill_line16_from_lut(encode_line16, pix, scanline_lut_dim, (uint)pixels_in_scanline);
		} else if (mode == (uint32_t)SCANLINE_SOLID) {
			/* Solid: intensity flat RGB565. */
			fill_line16_const(encode_line16, rgb565_scanline_flat, (uint)pixels_in_scanline);
		} else if (mode == (uint32_t)SCANLINE_BLEND) {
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

static void dvi_recycle_tmds_buffers(struct dvi_inst *inst)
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
	dim_job_id++;
	__dmb();
	dim_job_pending = 0;
	dim_job_done = 0;
}


/* Logo/OSD composite for the bright line. Called after dim_job_pending so
 * the copy overlaps core 0's blend instead of running before the line starts.
 * Dim Off also composites the boot logo (see dvi_poll_dim_encode mode==0). */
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
	/* Dual-core hybrid: bright RGB332-LUT/8bpp on core1;
	 * dim Off also RGB332/8bpp; dim 1-7 LUT16/RGB565 on core0.
	 * Boot logo: bright always; dim Off also (mode==0 gate in poll_dim_encode). */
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
	pix = bright_pix_overlay(pix, (uint16_t)dim_line_index);
	/* Bright: RGB332 LUT. Logo and menu are already RGB222 in empty_scanline. */
	dvi_encode_rgb332_lut_into(pix, bright, inst->timing->h_active_pixels, encode_line8);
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
		return;
	}
	while (!queue_try_add_u32(&inst->q_tmds_valid, &dim_tmdsbuf)) {
		if (dvi_pause_req == 1) {
			return;
		}
		tight_loop_contents();
	}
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
			printf("%s: pause ack stop (req 1->2)\n", __func__);
			dvi_stop(inst);
			dvi_recycle_tmds_buffers(inst);
			__dmb();
			dvi_pause_req = 2;
			__dmb();
			while (dvi_pause_req != 3) {
				tight_loop_contents();
			}
			printf("%s: pause resume (req 3) prefill+start\n", __func__);
			dvi_sms_prefill(inst, curr_framebuffer, 3);
			dvi_sms_start(inst);
			__dmb();
			dvi_pause_req = 0;
			__dmb();
			printf("%s: pause clear (req=0)\n", __func__);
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
