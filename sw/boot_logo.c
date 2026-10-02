#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>

#include "pico/stdlib.h"
#include "pico/platform.h"

#include "ff.h"
#include "pngle.h"
#include "boot_logo.h"
#include "petscii_font.h"

/* Declarations only - do not pull in calloc/free remaps into this TU. */
void boot_logo_png_scratch_begin(void *base, size_t bytes);
void *boot_logo_png_calloc(size_t nmemb, size_t size);
void boot_logo_png_free(void *ptr);

#define BOOT_LOGO_MAX_PIX     ((size_t)BOOT_LOGO_PNG_MAX_W * (size_t)BOOT_LOGO_PNG_MAX_H)

/* "RGBlast SMS": cells 0-6, one gap, cells 8-10. OSD badges stay 26 cells wide. */
#define BOOT_LOGO_SPLASH_CELLS 11
#define BOOT_LOGO_SPLASH_W (BOOT_LOGO_SPLASH_CELLS * BOOT_LOGO_ADVANCE + 2 * BOOT_LOGO_PAD_X)

/* Splash plate and custom logo share this bitmap. Splash is 96x14 at the
 * top; custom PNG cropped into BOOT_LOGO_PNG_MAX (96x32). Composite reads RAM. */
static uint8_t boot_logo_ram[BOOT_LOGO_MAX_PIX];
static uint8_t boot_logo_w = BOOT_LOGO_SPLASH_W;
static uint8_t boot_logo_h = BOOT_LOGO_BADGE_H;
static bool boot_logo_custom = false;
volatile bool boot_logo_active = false;
static uint32_t boot_logo_deadline_us = 0;

uint8_t menu_badge[BOOT_LOGO_BADGE_H][BOOT_LOGO_BADGE_W];
volatile bool menu_osd_active = false;
static uint8_t logo_draw_max_h = BOOT_LOGO_BADGE_H;
/* Flat so the splash plate and the 216-wide menu badge can share the painter. */
static uint8_t *logo_pix = boot_logo_ram;
static int logo_pix_w = BOOT_LOGO_SPLASH_W;

_Static_assert(BOOT_LOGO_SPLASH_W <= BOOT_LOGO_PNG_MAX_W, "splash wider than logo ram");
_Static_assert(BOOT_LOGO_BADGE_H <= BOOT_LOGO_PNG_MAX_H, "splash taller than logo ram");
_Static_assert((BOOT_LOGO_BADGE_H * BOOT_LOGO_SPLASH_W) <= (int)BOOT_LOGO_MAX_PIX,
	"splash plate exceeds logo ram");

static void logo_bind(uint8_t *pix, int w, int h)
{
	logo_pix = pix;
	logo_pix_w = w;
	logo_draw_max_h = (uint8_t)h;
}

/* --- bump allocator (used by pngle.c via -include boot_logo_png_alloc.h) --- */

static uint8_t *s_png_bump_cur;
static uint8_t *s_png_bump_end;

void boot_logo_png_scratch_begin(void *base, size_t bytes)
{
	if (!base || bytes == 0) {
		s_png_bump_cur = NULL;
		s_png_bump_end = NULL;
		return;
	}
	uintptr_t p = ((uintptr_t)base + 7u) & ~(uintptr_t)7u;
	uint8_t *end = (uint8_t *)base + bytes;
	if (p >= (uintptr_t)end) {
		s_png_bump_cur = NULL;
		s_png_bump_end = NULL;
		return;
	}
	s_png_bump_cur = (uint8_t *)p;
	s_png_bump_end = end;
}

void *boot_logo_png_calloc(size_t nmemb, size_t size)
{
	if (nmemb == 0 || size == 0) return NULL;
	if (size > (SIZE_MAX / nmemb)) {
		printf("%s: bump calloc overflow\n", __func__);
		fflush(stdout);
		return NULL;
	}
	size_t need = nmemb * size;
	if (!s_png_bump_cur || !s_png_bump_end) {
		printf("%s: bump calloc fail need %u (no arena)\n", __func__, (unsigned)need);
		fflush(stdout);
		return NULL;
	}
	uintptr_t cur = ((uintptr_t)s_png_bump_cur + 7u) & ~(uintptr_t)7u;
	if (cur + need > (uintptr_t)s_png_bump_end) {
		printf("%s: bump calloc fail need %u remain %u\n",
			__func__,
			(unsigned)need,
			(unsigned)((uintptr_t)s_png_bump_end > cur
				? (uintptr_t)s_png_bump_end - cur : 0u));
		fflush(stdout);
		return NULL;
	}
	void *p = (void *)cur;
	s_png_bump_cur = (uint8_t *)(cur + need);
	memset(p, 0, need);
	return p;
}

void boot_logo_png_free(void *ptr)
{
	(void)ptr; /* bump: no-op (arena reset via scratch_begin) */
}

/* pngle_t (~44KiB) placed in caller scratch - not heap. Release = pngle_reset only. */

static pngle_t *logo_pngle_acquire(void *scratch, size_t scratch_bytes, void **bump_base_out, size_t *bump_len_out)
{
	if (!scratch) {
		printf("%s: scratch null\n", __func__);
		fflush(stdout);
		return NULL;
	}
	uintptr_t p = (uintptr_t)scratch;
	uintptr_t aligned = (p + 7u) & ~(uintptr_t)7u;
	size_t pad = (size_t)(aligned - p);
	if (scratch_bytes < pad + (size_t)PNGLE_T_SIZE) {
		printf("%s: scratch too small (need %u have %u)\n",
			__func__,
			(unsigned)(pad + (size_t)PNGLE_T_SIZE), (unsigned)scratch_bytes);
		fflush(stdout);
		return NULL;
	}
	pngle_t *pngle = (pngle_t *)aligned;
	*bump_base_out = (void *)(aligned + (size_t)PNGLE_T_SIZE);
	*bump_len_out = scratch_bytes - pad - (size_t)PNGLE_T_SIZE;
	printf("%s: pngle_t @ scratch (+%u) size %u, bump %u\n",
		__func__,
		(unsigned)pad, (unsigned)PNGLE_T_SIZE, (unsigned)*bump_len_out);
	fflush(stdout);
	memset(pngle, 0, (size_t)PNGLE_T_SIZE);
	pngle_reset(pngle);
	return pngle;
}

static void logo_pngle_release(pngle_t *pngle)
{
	if (pngle) pngle_reset(pngle);
}

static void logo_bind_splash(void)
{
	logo_bind(boot_logo_ram, BOOT_LOGO_SPLASH_W, BOOT_LOGO_BADGE_H);
}

/* Copy decoded pixels out of IMAGE_DATA before capture reuses that buffer. */
static void logo_use_ram(uint16_t w, uint16_t h, const uint8_t *pix)
{
	size_t n = (size_t)w * (size_t)h;
	if (!pix || w == 0 || h == 0 || n > BOOT_LOGO_MAX_PIX) {
		return;
	}
	memcpy(boot_logo_ram, pix, n);
	boot_logo_w = (uint8_t)w;
	boot_logo_h = (uint8_t)h;
	boot_logo_custom = true;
}

static inline uint8_t rgb888_to_pix6(uint8_t r, uint8_t g, uint8_t b)
{
	return (uint8_t)(((r >> 6) << 4) | ((g >> 6) << 2) | (b >> 6));
}

static bool logo_outside_chamfer(int x, int y, int w, int h, int c)
{
	if (x < 0 || y < 0 || x >= w || y >= h) return true;
	if (c <= 0) return false;
	if (x + y < c) return true;
	if ((w - 1 - x) + y < c) return true;
	if (x + (h - 1 - y) < c) return true;
	if ((w - 1 - x) + (h - 1 - y) < c) return true;
	return false;
}

static void logo_draw_badge(void)
{
	const int w = logo_pix_w;
	const int h = (int)logo_draw_max_h;
	const int c = BOOT_LOGO_CHAMFER;
	const int c_in = (c > 1) ? (c - 1) : 0;
	for (int y = 0; y < h; y++) {
		uint8_t *row = logo_pix + (size_t)y * (size_t)w;
		for (int x = 0; x < w; x++) {
			if (logo_outside_chamfer(x, y, w, h, c)) continue;
			row[x] = logo_outside_chamfer(x - 1, y - 1, w - 2, h - 2, c_in)
				? PIX6_LOGO_BORDER : PIX6_LOGO_BG;
		}
	}
}

static void logo_draw_char(int x0, int y0, char c, uint8_t pix6)
{
	if (c == ' ') return;
	const uint8_t *rows = petscii_glyph_rows(c);
	if (!rows) return;
	const int scale = BOOT_LOGO_SCALE;
	const int msb = BOOT_LOGO_FONT_W - 1;
	for (int row = 0; row < BOOT_LOGO_FONT_H; row++) {
		uint8_t bits = rows[row];
		for (int col = 0; col < BOOT_LOGO_FONT_W; col++) {
			if (!(bits & (1u << (msb - col)))) continue;
			for (int sy = 0; sy < scale; sy++) {
				for (int sx = 0; sx < scale; sx++) {
					int x = x0 + col * scale + sx;
					int y = y0 + row * scale + sy;
					if (x >= 0 && y >= 0 && x < logo_pix_w && y < (int)logo_draw_max_h) {
						logo_pix[(size_t)y * (size_t)logo_pix_w + (size_t)x] = pix6;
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


static void logo_draw_procedural(void)
{
	logo_bind_splash();
	memset(boot_logo_ram, BOOT_LOGO_TRANSPARENT, (size_t)BOOT_LOGO_BADGE_H * (size_t)BOOT_LOGO_SPLASH_W);
	boot_logo_w = BOOT_LOGO_SPLASH_W;
	boot_logo_h = BOOT_LOGO_BADGE_H;
	logo_draw_badge();
	const int a = BOOT_LOGO_ADVANCE;
	const int tx = BOOT_LOGO_PAD_X;
	const int ty = BOOT_LOGO_PAD_Y;
	logo_draw_char(tx + 0 * a, ty, 'R', PIX6_RED);
	logo_draw_char(tx + 1 * a, ty, 'G', PIX6_GREEN);
	logo_draw_char(tx + 2 * a, ty, 'B', PIX6_BLUE);
	logo_draw_string(tx + 3 * a, ty, "last", PIX6_WHITE);
	logo_draw_string(tx + 8 * a, ty, "SMS", PIX6_WHITE);
}

typedef struct {
	uint8_t *pix;
	uint16_t dw;
	uint16_t dh;
	size_t staging_cap; /* bytes reserved at end of scratch */
	bool done;
	bool fatal;
} logo_png_ctx_t;

static bool png_ok_header(const uint8_t *buf, uint32_t sz)
{
	if (sz < 33) return false;
	static const uint8_t sig[8] = { 137, 80, 78, 71, 13, 10, 26, 10 };
	if (memcmp(buf, sig, 8) != 0) return false;
	if (buf[12] != 'I' || buf[13] != 'H' || buf[14] != 'D' || buf[15] != 'R') return false;
	if (buf[28] != 0) return false; /* interlaced: skip for boot logo */
	uint8_t bd = buf[24];
	uint8_t ct = buf[25];
	if (!(bd == 8 || (ct == 0 && bd <= 8) || (ct == 3 && bd <= 8))) return false;
	return ct == 0 || ct == 2 || ct == 3 || ct == 4 || ct == 6;
}

static void logo_png_on_init(pngle_t *pngle, uint32_t w, uint32_t h)
{
	logo_png_ctx_t *ctx = (logo_png_ctx_t *)pngle_get_user_data(pngle);
	pngle_ihdr_t *ihdr = pngle_get_ihdr(pngle);
	if (ihdr) {
		printf("%s: pngle ihdr %lux%lu ct=%u bd=%u interlace=%u\n",
			__func__,
			(unsigned long)ihdr->width, (unsigned long)ihdr->height,
			(unsigned)ihdr->color_type, (unsigned)ihdr->depth, (unsigned)ihdr->interlace);
		fflush(stdout);
		if (ihdr->interlace != 0) {
			printf("%s: interlaced reject\n", __func__);
			fflush(stdout);
			ctx->fatal = true;
			return;
		}
	}
	if (w == 0 || h == 0) {
		ctx->fatal = true;
		return;
	}
	uint16_t dw = (w > BOOT_LOGO_PNG_MAX_W) ? BOOT_LOGO_PNG_MAX_W : (uint16_t)w;
	uint16_t dh = (h > BOOT_LOGO_PNG_MAX_H) ? BOOT_LOGO_PNG_MAX_H : (uint16_t)h;
	size_t need = (size_t)dw * dh;
	if (!ctx->pix || need > ctx->staging_cap) {
		printf("%s: staging too small need %u have %u\n",
			__func__,
			(unsigned)need, (unsigned)ctx->staging_cap);
		fflush(stdout);
		ctx->fatal = true;
		return;
	}
	printf("%s: pix staging %u (end of IMAGE_DATA scratch)\n", __func__, (unsigned)need);
	fflush(stdout);
	memset(ctx->pix, BOOT_LOGO_TRANSPARENT, need);
	ctx->dw = dw;
	ctx->dh = dh;
	printf("%s: dest %ux%u (png %lux%lu)\n",
		__func__,
		(unsigned)dw, (unsigned)dh, (unsigned long)w, (unsigned long)h);
	fflush(stdout);
}

static void logo_png_on_draw(pngle_t *pngle, uint32_t x, uint32_t y, uint32_t w, uint32_t h, const uint8_t rgba[4])
{
	logo_png_ctx_t *ctx = (logo_png_ctx_t *)pngle_get_user_data(pngle);
	if (!ctx || !ctx->pix || ctx->fatal) return;
	uint8_t pix6 = (rgba[3] < 128) ? BOOT_LOGO_TRANSPARENT
		: rgb888_to_pix6(rgba[0], rgba[1], rgba[2]);
	/* Interlace / filter may pass a solid rectangle; fill cropped region. */
	for (uint32_t iy = 0; iy < h; iy++) {
		uint32_t py = y + iy;
		if (py >= ctx->dh) break;
		for (uint32_t ix = 0; ix < w; ix++) {
			uint32_t px = x + ix;
			if (px >= ctx->dw) break;
			ctx->pix[py * ctx->dw + px] = pix6;
		}
	}
}

static void logo_png_on_done(pngle_t *pngle)
{
	logo_png_ctx_t *ctx = (logo_png_ctx_t *)pngle_get_user_data(pngle);
	if (ctx && !ctx->fatal && ctx->pix) ctx->done = true;
}

bool boot_logo_try_load_png(void *scratch, size_t scratch_bytes)
{
	static const char *const names[] = {
		"0:/logo.png", "0:/LOGO.PNG", "logo.png", "LOGO.PNG",
	};
	FIL fil;
	FRESULT fr = FR_NO_FILE;
	const char *opened = NULL;
	for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		fr = f_open(&fil, names[i], FA_READ);
		if (fr == FR_OK) {
			opened = names[i];
			break;
		}
	}
	if (fr != FR_OK) {
		printf("%s: open failed fr=%d\n", __func__, (int)fr);
		return false;
	}
	printf("%s: opened %s\n", __func__, opened);
	fflush(stdout);

	FSIZE_t sz = f_size(&fil);
	printf("%s: size %lu\n", __func__, (unsigned long)sz);
	fflush(stdout);
	if (sz < 33 || sz > 128u * 1024u) {
		f_close(&fil);
		printf("%s: size reject\n", __func__);
		return false;
	}

	/* Peek IHDR for breadcrumbs / early reject / staging layout. */
	uint8_t hdr[33];
	UINT br = 0;
	fr = f_read(&fil, hdr, sizeof(hdr), &br);
	if (fr != FR_OK || br != sizeof(hdr)) {
		f_close(&fil);
		printf("%s: hdr read fail fr=%d br=%u\n", __func__, (int)fr, (unsigned)br);
		return false;
	}
	printf("%s: ihdr ct=%u bd=%u interlace=%u\n",
		__func__, (unsigned)hdr[25], (unsigned)hdr[24], (unsigned)hdr[28]);
	fflush(stdout);
	if (!png_ok_header(hdr, (uint32_t)sizeof(hdr))) {
		f_close(&fil);
		printf("%s: header reject\n", __func__);
		return false;
	}

	uint32_t png_w = ((uint32_t)hdr[16] << 24) | ((uint32_t)hdr[17] << 16)
		| ((uint32_t)hdr[18] << 8) | (uint32_t)hdr[19];
	uint32_t png_h = ((uint32_t)hdr[20] << 24) | ((uint32_t)hdr[21] << 16)
		| ((uint32_t)hdr[22] << 8) | (uint32_t)hdr[23];
	uint16_t stage_w = (png_w > BOOT_LOGO_PNG_MAX_W) ? BOOT_LOGO_PNG_MAX_W : (uint16_t)png_w;
	uint16_t stage_h = (png_h > BOOT_LOGO_PNG_MAX_H) ? BOOT_LOGO_PNG_MAX_H : (uint16_t)png_h;
	if (stage_w == 0 || stage_h == 0) {
		f_close(&fil);
		printf("%s: zero dimensions\n", __func__);
		return false;
	}
	size_t stage_pix = (size_t)stage_w * (size_t)stage_h;
	/* Reserve end of scratch for staging; pngle+bump get the front. */
	size_t stage_reserve = BOOT_LOGO_MAX_PIX; /* always carve max so layout is stable */
	if (scratch_bytes < (size_t)PNGLE_T_SIZE + stage_reserve + 512u) {
		f_close(&fil);
		printf("%s: scratch fit fail have %u need pngle+%u+bump\n",
			__func__, (unsigned)scratch_bytes, (unsigned)stage_reserve);
		fflush(stdout);
		return false;
	}
	uint8_t *scratch_u8 = (uint8_t *)scratch;
	uint8_t *staging = scratch_u8 + scratch_bytes - stage_reserve;
	size_t pngle_region = scratch_bytes - stage_reserve;
	printf("%s: scratch %u; pngle region %u; staging @ end %u (want %ux%u=%u)\n",
		__func__, (unsigned)scratch_bytes, (unsigned)pngle_region, (unsigned)stage_reserve,
		(unsigned)stage_w, (unsigned)stage_h, (unsigned)stage_pix);
	fflush(stdout);

	fr = f_lseek(&fil, 0);
	if (fr != FR_OK) {
		f_close(&fil);
		printf("%s: seek fail fr=%d\n", __func__, (int)fr);
		return false;
	}

	void *bump_base = NULL;
	size_t bump_len = 0;
	pngle_t *pngle = logo_pngle_acquire(scratch, pngle_region, &bump_base, &bump_len);
	if (!pngle) {
		f_close(&fil);
		printf("%s: pngle acquire failed\n", __func__);
		fflush(stdout);
		return false;
	}
	boot_logo_png_scratch_begin(bump_base, bump_len);

	logo_png_ctx_t ctx = { 0 };
	ctx.pix = staging;
	ctx.dw = stage_w;
	ctx.dh = stage_h;
	ctx.staging_cap = stage_reserve;
	pngle_set_user_data(pngle, &ctx);
	pngle_set_init_callback(pngle, logo_png_on_init);
	pngle_set_draw_callback(pngle, logo_png_on_draw);
	pngle_set_done_callback(pngle, logo_png_on_done);

	printf("%s: pngle_feed...\n", __func__);
	fflush(stdout);

	uint8_t buf[1024];
	size_t remain = 0;
	bool feed_err = false;
	for (;;) {
		if (ctx.fatal || ctx.done) break;
		if (remain >= sizeof(buf)) {
			printf("%s: feed buffer exceeded\n", __func__);
			fflush(stdout);
			feed_err = true;
			break;
		}
		br = 0;
		fr = f_read(&fil, buf + remain, (UINT)(sizeof(buf) - remain), &br);
		if (fr != FR_OK) {
			printf("%s: read fail fr=%d\n", __func__, (int)fr);
			fflush(stdout);
			feed_err = true;
			break;
		}
		if (br == 0) break;

		int fed = pngle_feed(pngle, buf, remain + br);
		if (fed < 0) {
			printf("%s: pngle_feed err: %s\n", __func__, pngle_error(pngle));
			fflush(stdout);
			feed_err = true;
			break;
		}
		remain = remain + br - (size_t)fed;
		if (remain > 0) memmove(buf, buf + fed, remain);
		if (ctx.fatal || ctx.done) break;
	}
	f_close(&fil);

	bool ok = ctx.done && ctx.pix && !ctx.fatal && !feed_err;
	if (!ok) {
		printf("%s: decode fail done=%d fatal=%d pix=%p\n",
			__func__, (int)ctx.done, (int)ctx.fatal, (void *)ctx.pix);
		fflush(stdout);
		logo_pngle_release(pngle);
		return false;
	}

	printf("%s: decode ok %ux%u\n", __func__, (unsigned)ctx.dw, (unsigned)ctx.dh);
	fflush(stdout);
	logo_pngle_release(pngle);

	logo_use_ram(ctx.dw, ctx.dh, staging);
	printf("%s: pix ready %ux%u in RAM\n",
		__func__, (unsigned)ctx.dw, (unsigned)ctx.dh);
	fflush(stdout);
	return true;
}


static void status_osd_ensure_menu_plate(void);
static uint32_t boot_logo_hold_us;

void boot_logo_init(uint32_t seconds)
{
	if (!boot_logo_custom) {
		logo_draw_procedural();
	}
	boot_logo_deadline_us = 0;
	if (seconds > BOOT_LOGO_SEC_MAX) {
		seconds = BOOT_LOGO_SEC_MAX;
	}
	boot_logo_hold_us = seconds * 1000000u;
	boot_logo_active = (seconds != 0u);
	/* Blue plate painted into menu_badge before DVI. Open only rewrites glyphs. */
	status_osd_ensure_menu_plate();
}

void __not_in_flash_func(boot_logo_poll_deadline)(void)
{
	if (!boot_logo_active) {
		return;
	}
	if (boot_logo_deadline_us == 0) {
		boot_logo_deadline_us = time_us_32() + boot_logo_hold_us;
	} else if ((int32_t)(time_us_32() - boot_logo_deadline_us) >= 0) {
		boot_logo_active = false;
	}
}

const uint8_t *__not_in_flash_func(boot_logo_row)(uint16_t row, uint16_t *out_w)
{
	if (row >= boot_logo_h) {
		return NULL;
	}
	if (out_w) {
		*out_w = boot_logo_w;
	}
	return boot_logo_ram + (size_t)row * (size_t)boot_logo_w;
}

void __not_in_flash_func(boot_logo_composite_scanline)(uint8_t *dst, uint16_t vis_y, uint16_t width)
{
	/* RGB222 overlay for Off (identity encode) and non-Off bright (RGB332 LUT). */
	boot_logo_poll_deadline();
	if (!boot_logo_active) return;
	if (vis_y < BOOT_LOGO_MARGIN_Y) return;
	uint16_t row = (uint16_t)(vis_y - BOOT_LOGO_MARGIN_Y);
	uint16_t lw;
	const uint8_t *src = boot_logo_row(row, &lw);
	if (!src) return;
	const uint16_t x0 = BOOT_LOGO_MARGIN_X;
	if (x0 >= width) return;
	uint16_t n = lw;
	if ((uint16_t)(x0 + n) > width) n = (uint16_t)(width - x0);
	uint8_t *out = dst + x0;
	for (uint16_t x = 0; x < n; x++) {
		uint8_t p = src[x];
		if (p != BOOT_LOGO_TRANSPARENT) out[x] = p;
	}
}
static void status_osd_paint_plate(uint8_t (*badge)[BOOT_LOGO_BADGE_W], int h)
{
	for (int y = 0; y < h; y++) {
		for (int x = 0; x < BOOT_LOGO_BADGE_W; x++) {
			if (badge[y][x] == PIX6_LOGO_BORDER) {
				badge[y][x] = PIX6_WHITE;
			} else if (badge[y][x] == PIX6_LOGO_BG) {
				badge[y][x] = PIX6_BLUE;
			}
		}
	}
}

/* Last menu string (incl. ^ prefix) for partial glyph rewrite. */
static char menu_osd_last[BOOT_LOGO_NCHARS + 1];

/* Deferred open: prepare badge while inactive, publish with flag flip (mirrors hide).
 * IDLE -> PREPARE (plate memcpy + glyphs, cold only) -> PUBLISH (menu_osd_active=1).
 * Warm reopen (badge still matches menu_osd_last): begin skips PREPARE, step is flag-only. */
typedef enum {
	MENU_OSD_OPEN_IDLE = 0,
	MENU_OSD_OPEN_PREPARE,
	MENU_OSD_OPEN_PUBLISH,
} menu_osd_open_phase_t;

static menu_osd_open_phase_t menu_osd_open_phase = MENU_OSD_OPEN_IDLE;
static char menu_osd_open_buf[BOOT_LOGO_NCHARS + 1];
/* After first successful prepare (or live show_menu), badge RAM stays valid across hide. */
static bool menu_badge_ready;

/* Chamfer+blue plate painted once into menu_badge. Later opens only rewrite glyphs. */
static bool menu_plate_ready;

static void status_osd_ensure_menu_plate(void)
{
	if (menu_plate_ready) {
		return;
	}
	memset(menu_badge, BOOT_LOGO_TRANSPARENT, sizeof(menu_badge));
	logo_bind(&menu_badge[0][0], BOOT_LOGO_BADGE_W, BOOT_LOGO_BADGE_H);
	logo_draw_badge();
	status_osd_paint_plate(menu_badge, BOOT_LOGO_BADGE_H);
	logo_bind_splash();
	menu_plate_ready = true;
}

/* Clear glyph cells [cell0, cell0+ncells) inside the blue plate (no border touch). */
static void status_osd_fill_text_cells(uint8_t (*badge)[BOOT_LOGO_BADGE_W], int cell0, int ncells)
{
	if (ncells <= 0) {
		return;
	}
	if (cell0 < 0) {
		cell0 = 0;
	}
	int x0 = BOOT_LOGO_PAD_X + cell0 * BOOT_LOGO_ADVANCE;
	int x1 = x0 + ncells * BOOT_LOGO_ADVANCE;
	const int x_lim = BOOT_LOGO_PAD_X + BOOT_LOGO_TEXT_W;
	if (x0 >= x_lim) {
		return;
	}
	if (x1 > x_lim) {
		x1 = x_lim;
	}
	const int y0 = BOOT_LOGO_PAD_Y;
	const int y1 = y0 + BOOT_LOGO_TEXT_H;
	for (int y = y0; y < y1; y++) {
		for (int x = x0; x < x1; x++) {
			badge[y][x] = PIX6_BLUE;
		}
	}
}

static void status_osd_copy_clipped(char *buf, const char *text, uint max_n)
{
	uint n = 0;
	if (!text) {
		text = "";
	}
	for (; text[n] && n < max_n; n++) {
		buf[n] = text[n];
	}
	buf[n] = 0;
}

void status_osd_show_menu(const char *text)
{
	char buf[BOOT_LOGO_NCHARS + 1];
	/* Front cue: stacked up/down chevron (^ glyph) so Up/Down = switch items. */
	buf[0] = '^';
	buf[1] = ' ';
	status_osd_copy_clipped(buf + 2, text, BOOT_LOGO_NCHARS - 2u);

	/* Live updates require an already-built plate; staged open owns first paint. */
	if (!menu_osd_active) {
		status_osd_menu_open_begin(text);
		return;
	}

	logo_bind(&menu_badge[0][0], BOOT_LOGO_BADGE_W, BOOT_LOGO_BADGE_H);

	/*
	 * Live L/R/U/D: keep chamfer/plate; only rewrite glyph cells that
	 * changed (or trailing cells when length shrinks).
	 */
	uint old_len = 0;
	uint new_len = 0;
	while (menu_osd_last[old_len]) {
		old_len++;
	}
	while (buf[new_len]) {
		new_len++;
	}
	uint i = 0;
	uint lim = (old_len < new_len) ? old_len : new_len;
	while (i < lim && menu_osd_last[i] == buf[i]) {
		i++;
	}
	uint end = (old_len > new_len) ? old_len : new_len;
	if (i < end) {
		status_osd_fill_text_cells(menu_badge, (int)i, (int)(end - i));
		int x = BOOT_LOGO_PAD_X + (int)i * BOOT_LOGO_ADVANCE;
		const char *s = buf + i;
		for (; *s; s++) {
			logo_draw_char(x, BOOT_LOGO_PAD_Y, *s, PIX6_WHITE);
			x += BOOT_LOGO_ADVANCE;
		}
	}

	memcpy(menu_osd_last, buf, sizeof(menu_osd_last));
	menu_badge_ready = true;

	logo_bind_splash();
	__dmb();
}

static bool status_osd_menu_text_eq(const char *a, const char *b)
{
	if (!a || !b) {
		return a == b;
	}
	while (*a && *a == *b) {
		a++;
		b++;
	}
	return *a == *b;
}

bool status_osd_menu_open_begin(const char *text)
{
	menu_osd_open_buf[0] = '^';
	menu_osd_open_buf[1] = ' ';
	status_osd_copy_clipped(menu_osd_open_buf + 2, text, BOOT_LOGO_NCHARS - 2u);
	/* Keep invisible until PUBLISH; composite stays off during any rebuild. */
	menu_osd_active = false;
	__dmb();

	/* Warm reopen: hide left badge+last text intact — open is flag-only like close. */
	if (menu_badge_ready && status_osd_menu_text_eq(menu_osd_open_buf, menu_osd_last)) {
		menu_osd_open_phase = MENU_OSD_OPEN_PUBLISH;
		__dmb();
		return false;
	}

	menu_osd_open_phase = MENU_OSD_OPEN_PREPARE;
	__dmb();
	return true; /* rebuild needed */
}

bool status_osd_menu_open_busy(void)
{
	return menu_osd_open_phase != MENU_OSD_OPEN_IDLE;
}

bool status_osd_menu_open_step(void)
{
	/* Caller: vblank. Prepare while inactive; publish is flag+dmb only. */
	switch (menu_osd_open_phase) {
	case MENU_OSD_OPEN_IDLE:
		return menu_osd_active;

	case MENU_OSD_OPEN_PREPARE:
		/* Plate is already in menu_badge. Clear the text cells and redraw glyphs.
		 * Still not compositing. Next blank is flag-only publish. */
		status_osd_ensure_menu_plate();
		logo_bind(&menu_badge[0][0], BOOT_LOGO_BADGE_W, BOOT_LOGO_BADGE_H);
		status_osd_fill_text_cells(menu_badge, 0, BOOT_LOGO_NCHARS);
		logo_draw_string(BOOT_LOGO_PAD_X, BOOT_LOGO_PAD_Y, menu_osd_open_buf, PIX6_WHITE);
		memcpy(menu_osd_last, menu_osd_open_buf, sizeof(menu_osd_last));
		logo_bind_splash();
		menu_badge_ready = true;
		menu_osd_open_phase = MENU_OSD_OPEN_PUBLISH;
		__dmb();
		return false;

	case MENU_OSD_OPEN_PUBLISH:
		/* Enable composite only here (caller must be in vblank, not mid-line). */
		menu_osd_active = true;
		__dmb();
		menu_osd_open_phase = MENU_OSD_OPEN_IDLE;
		return true;

	default:
		menu_osd_open_phase = MENU_OSD_OPEN_IDLE;
		return menu_osd_active;
	}
}

void status_osd_hide(void)
{
	/* Flag-only: stop compositing. No badge memset, no buffer clears, no underrun.
	 * Badge + menu_osd_last stay warm so next open can be flag-only. */
	menu_osd_active = false;
	menu_osd_open_phase = MENU_OSD_OPEN_IDLE;
	__dmb();
}

void status_osd_show_status(const char *text)
{
	/* Reuse menu_badge for a temporary status line (e.g. Saving Screenshot...).
	 * No ^ nav prefix. Cancel any staged open; paint plate+glyphs; publish now.
	 * Mid-active publish can tear one badge frame - acceptable for dump feedback. */
	char buf[BOOT_LOGO_NCHARS + 1];
	status_osd_copy_clipped(buf, text, BOOT_LOGO_NCHARS);
	menu_osd_open_phase = MENU_OSD_OPEN_IDLE;
	status_osd_ensure_menu_plate();
	logo_bind(&menu_badge[0][0], BOOT_LOGO_BADGE_W, BOOT_LOGO_BADGE_H);
	status_osd_fill_text_cells(menu_badge, 0, BOOT_LOGO_NCHARS);
	logo_draw_string(BOOT_LOGO_PAD_X, BOOT_LOGO_PAD_Y, buf, PIX6_WHITE);
	memcpy(menu_osd_last, buf, sizeof(menu_osd_last));
	menu_badge_ready = true;
	logo_bind_splash();
	menu_osd_active = true;
	__dmb();
}


