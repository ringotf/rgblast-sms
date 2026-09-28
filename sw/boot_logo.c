#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>

#include "pico/stdlib.h"
#include "pico/platform.h"
#include "pico/flash.h"
#include "hardware/flash.h"

#include "ff.h"
#include "pngle.h"
#include "boot_logo.h"
#include "hardware/sync.h"

/* Declarations only - do not pull in calloc/free remaps into this TU. */
void boot_logo_png_scratch_begin(void *base, size_t bytes);
void *boot_logo_png_calloc(size_t nmemb, size_t size);
void boot_logo_png_free(void *ptr);

typedef struct __attribute__((packed)) {
	uint32_t magic;
	uint16_t version;
	uint16_t w;
	uint16_t h;
} flash_logo_hdr_t;

#define FLASH_LOGO_HDR_SIZE   ((size_t)sizeof(flash_logo_hdr_t))
#define BOOT_LOGO_MAX_PIX     ((size_t)BOOT_LOGO_PNG_MAX_W * (size_t)BOOT_LOGO_PNG_MAX_H)
#define FLASH_LOGO_PAYLOAD_MAX (FLASH_LOGO_HDR_SIZE + BOOT_LOGO_MAX_PIX)

static uint8_t boot_logo_badge[BOOT_LOGO_BADGE_H][BOOT_LOGO_BADGE_W];
static const uint8_t *boot_logo_custom_pix;
static uint8_t boot_logo_w = BOOT_LOGO_BADGE_W;
static uint8_t boot_logo_h = BOOT_LOGO_BADGE_H;
static bool boot_logo_custom = false;
static volatile bool boot_logo_active = false;
static uint32_t boot_logo_deadline_us = 0;

static uint8_t status_badge[BOOT_LOGO_BADGE_H][BOOT_LOGO_BADGE_W];
static volatile bool status_osd_active = false;
static uint32_t status_osd_deadline_us = 0;
static uint8_t menu_badge[BOOT_LOGO_BADGE_H][BOOT_LOGO_BADGE_W];
static volatile bool menu_osd_active = false;
static uint8_t logo_draw_max_h = BOOT_LOGO_BADGE_H;
static uint8_t (*logo_glyph_dst)[BOOT_LOGO_BADGE_W] = boot_logo_badge;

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
		printf("boot logo: bump calloc overflow\n");
		fflush(stdout);
		return NULL;
	}
	size_t need = nmemb * size;
	if (!s_png_bump_cur || !s_png_bump_end) {
		printf("boot logo: bump calloc fail need %u (no arena)\n", (unsigned)need);
		fflush(stdout);
		return NULL;
	}
	uintptr_t cur = ((uintptr_t)s_png_bump_cur + 7u) & ~(uintptr_t)7u;
	if (cur + need > (uintptr_t)s_png_bump_end) {
		printf("boot logo: bump calloc fail need %u remain %u\n",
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
		printf("boot logo: scratch null\n");
		fflush(stdout);
		return NULL;
	}
	uintptr_t p = (uintptr_t)scratch;
	uintptr_t aligned = (p + 7u) & ~(uintptr_t)7u;
	size_t pad = (size_t)(aligned - p);
	if (scratch_bytes < pad + (size_t)PNGLE_T_SIZE) {
		printf("boot logo: scratch too small (need %u have %u)\n",
			(unsigned)(pad + (size_t)PNGLE_T_SIZE), (unsigned)scratch_bytes);
		fflush(stdout);
		return NULL;
	}
	pngle_t *pngle = (pngle_t *)aligned;
	*bump_base_out = (void *)(aligned + (size_t)PNGLE_T_SIZE);
	*bump_len_out = scratch_bytes - pad - (size_t)PNGLE_T_SIZE;
	printf("boot logo: pngle_t @ scratch (+%u) size %u, bump %u\n",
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

/* --- flash program (flash_safe_execute, same pattern as flash_fat / config) --- */

struct logo_erase_params {
	uint32_t offset;
	uint32_t len;
};

struct logo_program_params {
	uint32_t offset;
	const uint8_t *data;
	uint32_t len;
};

static void __not_in_flash_func(logo_safe_erase_cb)(void *param)
{
	struct logo_erase_params *e = (struct logo_erase_params *)param;
	flash_range_erase(e->offset, e->len);
}

static void __not_in_flash_func(logo_safe_program_cb)(void *param)
{
	struct logo_program_params *p = (struct logo_program_params *)param;
	flash_range_program(p->offset, p->data, p->len);
}

static bool logo_flash_commit(uint8_t *payload, size_t payload_len)
{
	if (payload_len < FLASH_LOGO_HDR_SIZE || payload_len > FLASH_LOGO_SIZE) {
		printf("boot logo: flash payload size reject %u (max %u)\n",
			(unsigned)payload_len, (unsigned)FLASH_LOGO_SIZE);
		fflush(stdout);
		return false;
	}

	uint32_t prog_len = (uint32_t)((payload_len + FLASH_PAGE_SIZE - 1u) & ~(FLASH_PAGE_SIZE - 1u));
	if (prog_len > FLASH_LOGO_SIZE) {
		printf("boot logo: flash prog_len %u exceeds slot\n", (unsigned)prog_len);
		fflush(stdout);
		return false;
	}
	if (prog_len > payload_len) {
		memset(payload + payload_len, 0xff, prog_len - payload_len);
	}

	const uint8_t *flash = (const uint8_t *)(XIP_BASE + FLASH_LOGO_OFFSET);
	if (memcmp(flash, payload, payload_len) == 0) {
		printf("boot logo: flash already matches (%u bytes), skip erase/program\n",
			(unsigned)payload_len);
		fflush(stdout);
		return true;
	}

	uint32_t erase_len = (prog_len + FLASH_SECTOR_SIZE - 1u) & ~(FLASH_SECTOR_SIZE - 1u);
	printf("boot logo: programming flash @ 0x%06X erase %u prog %u (payload %u)\n",
		(unsigned)FLASH_LOGO_OFFSET, (unsigned)erase_len, (unsigned)prog_len,
		(unsigned)payload_len);
	fflush(stdout);

	struct logo_erase_params e = { FLASH_LOGO_OFFSET, erase_len };
	int rc = flash_safe_execute(logo_safe_erase_cb, &e, 2000);
	if (rc != PICO_OK) {
		printf("boot logo: flash erase failed rc=%d\n", rc);
		fflush(stdout);
		return false;
	}

	struct logo_program_params p = { FLASH_LOGO_OFFSET, payload, prog_len };
	rc = flash_safe_execute(logo_safe_program_cb, &p, 2000);
	if (rc != PICO_OK) {
		printf("boot logo: flash program failed rc=%d\n", rc);
		fflush(stdout);
		return false;
	}

	printf("boot logo: flash programmed ok\n");
	fflush(stdout);
	return true;
}

static void logo_use_xip(uint16_t w, uint16_t h)
{
	boot_logo_custom_pix = (const uint8_t *)(XIP_BASE + FLASH_LOGO_OFFSET + FLASH_LOGO_HDR_SIZE);
	boot_logo_w = (uint8_t)w;
	boot_logo_h = (uint8_t)h;
	boot_logo_custom = true;
}

static inline uint8_t rgb888_to_pix6(uint8_t r, uint8_t g, uint8_t b)
{
	return (uint8_t)(((r >> 6) << 4) | ((g >> 6) << 2) | (b >> 6));
}

static const uint8_t *petscii_glyph_rows(char c)
{
	/* Full A-Z / a-z / 0-9 plus OSD punctuation for boot + menu labels. */
	static const uint8_t R[8] = { 0x7c, 0x66, 0x66, 0x7c, 0x6c, 0x66, 0x66, 0x00 };
	static const uint8_t G[8] = { 0x3c, 0x66, 0x60, 0x6e, 0x66, 0x66, 0x3c, 0x00 };
	static const uint8_t B[8] = { 0x7c, 0x66, 0x66, 0x7c, 0x66, 0x66, 0x7c, 0x00 };
	static const uint8_t S[8] = { 0x3c, 0x66, 0x60, 0x3c, 0x06, 0x66, 0x3c, 0x00 };
	static const uint8_t M[8] = { 0x63, 0x77, 0x7f, 0x6b, 0x63, 0x63, 0x63, 0x00 };
	static const uint8_t O[8] = { 0x3c, 0x66, 0x66, 0x66, 0x66, 0x66, 0x3c, 0x00 };
	static const uint8_t F[8] = { 0x7e, 0x60, 0x60, 0x7c, 0x60, 0x60, 0x60, 0x00 };
	static const uint8_t L[8] = { 0x60, 0x60, 0x60, 0x60, 0x60, 0x60, 0x7e, 0x00 };
	static const uint8_t U[8] = { 0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x3c, 0x00 };
	static const uint8_t A[8] = { 0x18, 0x3c, 0x66, 0x66, 0x7e, 0x66, 0x66, 0x00 };
	static const uint8_t C[8] = { 0x3c, 0x66, 0x60, 0x60, 0x60, 0x66, 0x3c, 0x00 };
	static const uint8_t K[8] = { 0x66, 0x6c, 0x78, 0x70, 0x78, 0x6c, 0x66, 0x00 };
	static const uint8_t E[8] = { 0x7e, 0x60, 0x60, 0x7c, 0x60, 0x60, 0x7e, 0x00 };
	static const uint8_t Y[8] = { 0x66, 0x66, 0x66, 0x3c, 0x18, 0x18, 0x18, 0x00 };
	static const uint8_t H[8] = { 0x66, 0x66, 0x66, 0x7e, 0x66, 0x66, 0x66, 0x00 };
	static const uint8_t I[8] = { 0x3c, 0x18, 0x18, 0x18, 0x18, 0x18, 0x3c, 0x00 };
	static const uint8_t J[8] = { 0x1e, 0x0c, 0x0c, 0x0c, 0x0c, 0x6c, 0x38, 0x00 };
	static const uint8_t N[8] = { 0x66, 0x76, 0x7e, 0x6e, 0x66, 0x66, 0x66, 0x00 };
	static const uint8_t P[8] = { 0x7c, 0x66, 0x66, 0x7c, 0x60, 0x60, 0x60, 0x00 };
	static const uint8_t Q[8] = { 0x3c, 0x66, 0x66, 0x66, 0x6a, 0x3c, 0x06, 0x00 };
	static const uint8_t T[8] = { 0x7e, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x00 };
	static const uint8_t V[8] = { 0x66, 0x66, 0x66, 0x66, 0x66, 0x3c, 0x18, 0x00 };
	static const uint8_t W[8] = { 0x63, 0x63, 0x63, 0x6b, 0x7f, 0x77, 0x63, 0x00 };
	static const uint8_t X[8] = { 0x66, 0x66, 0x3c, 0x18, 0x3c, 0x66, 0x66, 0x00 };
	static const uint8_t Z[8] = { 0x7e, 0x06, 0x0c, 0x18, 0x30, 0x60, 0x7e, 0x00 };
	static const uint8_t D0[8] = { 0x3c, 0x66, 0x6e, 0x76, 0x66, 0x66, 0x3c, 0x00 };
	static const uint8_t D1[8] = { 0x18, 0x38, 0x18, 0x18, 0x18, 0x18, 0x3c, 0x00 };
	static const uint8_t D2[8] = { 0x3c, 0x66, 0x06, 0x0c, 0x18, 0x30, 0x7e, 0x00 };
	static const uint8_t D3[8] = { 0x3c, 0x66, 0x06, 0x1c, 0x06, 0x66, 0x3c, 0x00 };
	static const uint8_t D4[8] = { 0x0c, 0x1c, 0x3c, 0x6c, 0x7e, 0x0c, 0x0c, 0x00 };
	static const uint8_t D5[8] = { 0x7e, 0x60, 0x7c, 0x06, 0x06, 0x66, 0x3c, 0x00 };
	static const uint8_t D6[8] = { 0x1c, 0x30, 0x60, 0x7c, 0x66, 0x66, 0x3c, 0x00 };
	static const uint8_t D7[8] = { 0x7e, 0x06, 0x0c, 0x18, 0x18, 0x18, 0x18, 0x00 };
	static const uint8_t D8[8] = { 0x3c, 0x66, 0x66, 0x3c, 0x66, 0x66, 0x3c, 0x00 };
	static const uint8_t D9[8] = { 0x3c, 0x66, 0x66, 0x3e, 0x06, 0x0c, 0x38, 0x00 };
	static const uint8_t UD[8] = { 0x7c, 0x66, 0x66, 0x66, 0x66, 0x66, 0x7c, 0x00 };
	static const uint8_t COLON[8] = { 0x00, 0x18, 0x18, 0x00, 0x18, 0x18, 0x00, 0x00 };
	static const uint8_t LT[8] = { 0x0c, 0x18, 0x30, 0x60, 0x30, 0x18, 0x0c, 0x00 };
	static const uint8_t GT[8] = { 0x30, 0x18, 0x0c, 0x06, 0x0c, 0x18, 0x30, 0x00 };
	/* Combined up/down chevron: menu cue that Up/Down switch items. */
	static const uint8_t UDARROW[8] = { 0x18, 0x3c, 0x7e, 0x00, 0x7e, 0x3c, 0x18, 0x00 };
	static const uint8_t PCT[8] = { 0x62, 0x66, 0x0c, 0x18, 0x30, 0x66, 0x46, 0x00 };
	static const uint8_t la[8] = { 0x00, 0x00, 0x3c, 0x06, 0x3e, 0x66, 0x3e, 0x00 };
	static const uint8_t lb[8] = { 0x60, 0x60, 0x7c, 0x66, 0x66, 0x66, 0x7c, 0x00 };
	static const uint8_t lc[8] = { 0x00, 0x00, 0x3c, 0x60, 0x60, 0x60, 0x3c, 0x00 };
	static const uint8_t ld[8] = { 0x06, 0x06, 0x3e, 0x66, 0x66, 0x66, 0x3e, 0x00 };
	static const uint8_t le[8] = { 0x00, 0x00, 0x3c, 0x66, 0x7e, 0x60, 0x3c, 0x00 };
	static const uint8_t lf[8] = { 0x1c, 0x30, 0x30, 0x7c, 0x30, 0x30, 0x30, 0x00 };
	static const uint8_t lg[8] = { 0x00, 0x00, 0x3e, 0x66, 0x66, 0x3e, 0x06, 0x3c };
	static const uint8_t lh[8] = { 0x60, 0x60, 0x7c, 0x66, 0x66, 0x66, 0x66, 0x00 };
	static const uint8_t li[8] = { 0x18, 0x00, 0x38, 0x18, 0x18, 0x18, 0x3c, 0x00 };
	static const uint8_t lj[8] = { 0x0c, 0x00, 0x0c, 0x0c, 0x0c, 0x6c, 0x38, 0x00 };
	static const uint8_t lk[8] = { 0x60, 0x60, 0x6c, 0x78, 0x78, 0x6c, 0x66, 0x00 };
	static const uint8_t ll[8] = { 0x38, 0x18, 0x18, 0x18, 0x18, 0x18, 0x3c, 0x00 };
	static const uint8_t lm[8] = { 0x00, 0x00, 0x66, 0x7f, 0x7f, 0x6b, 0x63, 0x00 };
	static const uint8_t ln[8] = { 0x00, 0x00, 0x6c, 0x76, 0x66, 0x66, 0x66, 0x00 };
	static const uint8_t lo[8] = { 0x00, 0x00, 0x3c, 0x66, 0x66, 0x66, 0x3c, 0x00 };
	static const uint8_t lp[8] = { 0x00, 0x00, 0x7c, 0x66, 0x66, 0x7c, 0x60, 0x60 };
	static const uint8_t lq[8] = { 0x00, 0x00, 0x3e, 0x66, 0x66, 0x3e, 0x06, 0x06 };
	static const uint8_t lr[8] = { 0x00, 0x00, 0x6c, 0x76, 0x60, 0x60, 0x60, 0x00 };
	static const uint8_t ls[8] = { 0x00, 0x00, 0x3c, 0x60, 0x3c, 0x06, 0x7c, 0x00 };
	static const uint8_t lt[8] = { 0x18, 0x18, 0x7e, 0x18, 0x18, 0x18, 0x0e, 0x00 };
	static const uint8_t lu[8] = { 0x00, 0x00, 0x66, 0x66, 0x66, 0x66, 0x3e, 0x00 };
	static const uint8_t lv[8] = { 0x00, 0x00, 0x66, 0x66, 0x66, 0x3c, 0x18, 0x00 };
	static const uint8_t lw[8] = { 0x00, 0x00, 0x63, 0x6b, 0x7f, 0x77, 0x63, 0x00 };
	static const uint8_t lx[8] = { 0x00, 0x00, 0x66, 0x3c, 0x18, 0x3c, 0x66, 0x00 };
	static const uint8_t ly[8] = { 0x00, 0x00, 0x66, 0x66, 0x66, 0x3e, 0x06, 0x3c };
	static const uint8_t lz[8] = { 0x00, 0x00, 0x7e, 0x0c, 0x18, 0x30, 0x7e, 0x00 };
	switch (c) {
	case 'R': return R;
	case 'G': return G;
	case 'B': return B;
	case 'S': return S;
	case 'M': return M;
	case 'O': return O;
	case 'F': return F;
	case 'L': return L;
	case 'U': return U;
	case 'A': return A;
	case 'C': return C;
	case 'K': return K;
	case 'E': return E;
	case 'Y': return Y;
	case 'H': return H;
	case 'I': return I;
	case 'J': return J;
	case 'N': return N;
	case 'P': return P;
	case 'Q': return Q;
	case 'T': return T;
	case 'V': return V;
	case 'W': return W;
	case 'X': return X;
	case 'Z': return Z;
	case '0': return D0;
	case '1': return D1;
	case '2': return D2;
	case '3': return D3;
	case '4': return D4;
	case '5': return D5;
	case '6': return D6;
	case '7': return D7;
	case '8': return D8;
	case '9': return D9;
	case 'D': return UD;
	case ':': return COLON;
	case '<': return LT;
	case '>': return GT;
	case '^': return UDARROW;
	case '%': return PCT;
	case 'a': return la;
	case 'b': return lb;
	case 'c': return lc;
	case 'd': return ld;
	case 'e': return le;
	case 'f': return lf;
	case 'g': return lg;
	case 'h': return lh;
	case 'i': return li;
	case 'j': return lj;
	case 'k': return lk;
	case 'l': return ll;
	case 'm': return lm;
	case 'n': return ln;
	case 'o': return lo;
	case 'p': return lp;
	case 'q': return lq;
	case 'r': return lr;
	case 's': return ls;
	case 't': return lt;
	case 'u': return lu;
	case 'v': return lv;
	case 'w': return lw;
	case 'x': return lx;
	case 'y': return ly;
	case 'z': return lz;
	default: return NULL;
	}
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
	const int w = BOOT_LOGO_BADGE_W;
	const int h = (int)logo_draw_max_h;
	const int c = BOOT_LOGO_CHAMFER;
	const int c_in = (c > 1) ? (c - 1) : 0;
	for (int y = 0; y < h; y++) {
		for (int x = 0; x < w; x++) {
			if (logo_outside_chamfer(x, y, w, h, c)) continue;
			logo_glyph_dst[y][x] = logo_outside_chamfer(x - 1, y - 1, w - 2, h - 2, c_in)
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
					if (x >= 0 && y >= 0 && x < BOOT_LOGO_BADGE_W && y < (int)logo_draw_max_h) {
						logo_glyph_dst[y][x] = pix6;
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
	logo_glyph_dst = boot_logo_badge;
	memset(boot_logo_badge, BOOT_LOGO_TRANSPARENT, sizeof(boot_logo_badge));
	boot_logo_w = BOOT_LOGO_BADGE_W;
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
		printf("boot logo: pngle ihdr %lux%lu ct=%u bd=%u interlace=%u\n",
			(unsigned long)ihdr->width, (unsigned long)ihdr->height,
			(unsigned)ihdr->color_type, (unsigned)ihdr->depth, (unsigned)ihdr->interlace);
		fflush(stdout);
		if (ihdr->interlace != 0) {
			printf("boot logo: interlaced reject\n");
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
		printf("boot logo: staging too small need %u have %u\n",
			(unsigned)need, (unsigned)ctx->staging_cap);
		fflush(stdout);
		ctx->fatal = true;
		return;
	}
	printf("boot logo: pix staging %u (end of IMAGE_DATA scratch)\n", (unsigned)need);
	fflush(stdout);
	memset(ctx->pix, BOOT_LOGO_TRANSPARENT, need);
	ctx->dw = dw;
	ctx->dh = dh;
	printf("boot logo: dest %ux%u (png %lux%lu)\n",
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
		printf("boot logo: open failed fr=%d\n", (int)fr);
		return false;
	}
	printf("boot logo: opened %s\n", opened);
	fflush(stdout);

	FSIZE_t sz = f_size(&fil);
	printf("boot logo: size %lu\n", (unsigned long)sz);
	fflush(stdout);
	if (sz < 33 || sz > 128u * 1024u) {
		f_close(&fil);
		printf("boot logo: size reject\n");
		return false;
	}

	/* Peek IHDR for breadcrumbs / early reject / staging layout. */
	uint8_t hdr[33];
	UINT br = 0;
	fr = f_read(&fil, hdr, sizeof(hdr), &br);
	if (fr != FR_OK || br != sizeof(hdr)) {
		f_close(&fil);
		printf("boot logo: hdr read fail fr=%d br=%u\n", (int)fr, (unsigned)br);
		return false;
	}
	printf("boot logo: ihdr ct=%u bd=%u interlace=%u\n",
		(unsigned)hdr[25], (unsigned)hdr[24], (unsigned)hdr[28]);
	fflush(stdout);
	if (!png_ok_header(hdr, (uint32_t)sizeof(hdr))) {
		f_close(&fil);
		printf("boot logo: header reject\n");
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
		printf("boot logo: zero dimensions\n");
		return false;
	}
	size_t stage_pix = (size_t)stage_w * (size_t)stage_h;
	/* Reserve end of scratch for staging; pngle+bump get the front. */
	size_t stage_reserve = BOOT_LOGO_MAX_PIX; /* always carve max so layout is stable */
	if (scratch_bytes < (size_t)PNGLE_T_SIZE + stage_reserve + 512u) {
		f_close(&fil);
		printf("boot logo: scratch fit fail have %u need pngle+%u+bump\n",
			(unsigned)scratch_bytes, (unsigned)stage_reserve);
		fflush(stdout);
		return false;
	}
	uint8_t *scratch_u8 = (uint8_t *)scratch;
	uint8_t *staging = scratch_u8 + scratch_bytes - stage_reserve;
	size_t pngle_region = scratch_bytes - stage_reserve;
	printf("boot logo: scratch %u; pngle region %u; staging @ end %u (want %ux%u=%u)\n",
		(unsigned)scratch_bytes, (unsigned)pngle_region, (unsigned)stage_reserve,
		(unsigned)stage_w, (unsigned)stage_h, (unsigned)stage_pix);
	fflush(stdout);

	fr = f_lseek(&fil, 0);
	if (fr != FR_OK) {
		f_close(&fil);
		printf("boot logo: seek fail fr=%d\n", (int)fr);
		return false;
	}

	void *bump_base = NULL;
	size_t bump_len = 0;
	pngle_t *pngle = logo_pngle_acquire(scratch, pngle_region, &bump_base, &bump_len);
	if (!pngle) {
		f_close(&fil);
		printf("boot logo: pngle acquire failed\n");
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

	printf("boot logo: pngle_feed...\n");
	fflush(stdout);

	uint8_t buf[1024];
	size_t remain = 0;
	bool feed_err = false;
	for (;;) {
		if (ctx.fatal || ctx.done) break;
		if (remain >= sizeof(buf)) {
			printf("boot logo: feed buffer exceeded\n");
			fflush(stdout);
			feed_err = true;
			break;
		}
		br = 0;
		fr = f_read(&fil, buf + remain, (UINT)(sizeof(buf) - remain), &br);
		if (fr != FR_OK) {
			printf("boot logo: read fail fr=%d\n", (int)fr);
			fflush(stdout);
			feed_err = true;
			break;
		}
		if (br == 0) break;

		int fed = pngle_feed(pngle, buf, remain + br);
		if (fed < 0) {
			printf("boot logo: pngle_feed err: %s\n", pngle_error(pngle));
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
		printf("boot logo: decode fail done=%d fatal=%d pix=%p\n",
			(int)ctx.done, (int)ctx.fatal, (void *)ctx.pix);
		fflush(stdout);
		logo_pngle_release(pngle);
		return false;
	}

	printf("boot logo: decode ok %ux%u\n", (unsigned)ctx.dw, (unsigned)ctx.dh);
	fflush(stdout);
	logo_pngle_release(pngle);

	/* Build flash payload at start of scratch (pngle region free; staging untouched). */
	size_t pix_n = (size_t)ctx.dw * (size_t)ctx.dh;
	size_t payload_len = FLASH_LOGO_HDR_SIZE + pix_n;
	uint32_t prog_len = (uint32_t)((payload_len + FLASH_PAGE_SIZE - 1u) & ~(FLASH_PAGE_SIZE - 1u));
	if ((size_t)prog_len > pngle_region || payload_len > FLASH_LOGO_SIZE) {
		printf("boot logo: payload layout fail payload=%u prog=%u region=%u\n",
			(unsigned)payload_len, (unsigned)prog_len, (unsigned)pngle_region);
		fflush(stdout);
		return false;
	}

	uint8_t *payload = scratch_u8;
	flash_logo_hdr_t *fh = (flash_logo_hdr_t *)payload;
	fh->magic = FLASH_LOGO_MAGIC;
	fh->version = (uint16_t)FLASH_LOGO_VERSION;
	fh->w = ctx.dw;
	fh->h = ctx.dh;
	memcpy(payload + FLASH_LOGO_HDR_SIZE, staging, pix_n);

	if (!logo_flash_commit(payload, payload_len)) {
		printf("boot logo: flash commit failed - PETSCII badge\n");
		fflush(stdout);
		return false;
	}

	logo_use_xip(ctx.dw, ctx.dh);
	printf("boot logo: pix ready %ux%u via XIP @ 0x%08lX\n",
		(unsigned)ctx.dw, (unsigned)ctx.dh,
		(unsigned long)(XIP_BASE + FLASH_LOGO_OFFSET + FLASH_LOGO_HDR_SIZE));
	fflush(stdout);
	return true;
}


static void status_osd_ensure_menu_plate_template(void);

void boot_logo_init(void)
{
	if (!boot_logo_custom) {
		logo_draw_procedural();
	}
	boot_logo_deadline_us = 0;
	boot_logo_active = true;
	/* Menu plate template built before DVI - open path stays memcpy+glyphs. */
	status_osd_ensure_menu_plate_template();
}

bool boot_logo_is_active(void)
{
	return boot_logo_active;
}

void __not_in_flash_func(boot_logo_composite_scanline)(uint8_t *dst, uint16_t vis_y, uint16_t width)
{
	if (!boot_logo_active) return;
	if (boot_logo_deadline_us == 0) {
		boot_logo_deadline_us = time_us_32() + (uint32_t)BOOT_LOGO_MS * 1000u;
	} else if ((int32_t)(time_us_32() - boot_logo_deadline_us) >= 0) {
		boot_logo_active = false;
		return;
	}
	if (vis_y < BOOT_LOGO_MARGIN_Y) return;
	uint16_t row = (uint16_t)(vis_y - BOOT_LOGO_MARGIN_Y);
	if (row >= boot_logo_h) return;
	const uint16_t x0 = BOOT_LOGO_MARGIN_X;
	if (x0 >= width) return;
	uint16_t n = boot_logo_w;
	if ((uint16_t)(x0 + n) > width) n = (uint16_t)(width - x0);
	const uint8_t *src = (boot_logo_custom && boot_logo_custom_pix)
		? (boot_logo_custom_pix + (size_t)row * boot_logo_w)
		: boot_logo_badge[row];
	uint8_t *out = dst + x0;
	for (uint16_t x = 0; x < n; x++) {
		uint8_t p = src[x];
		if (p != BOOT_LOGO_TRANSPARENT) out[x] = p;
	}
}
void status_osd_show(const char *text)
{
	if (menu_osd_active) {
		return;
	}
	if (!text) {
		text = "";
	}
	/* Paint off-line, then publish deadline before active so core1 cannot
	 * observe active==1 with a stale deadline of 0 and instantly expire. */
	logo_glyph_dst = status_badge;
	memset(status_badge, BOOT_LOGO_TRANSPARENT, sizeof(status_badge));
	logo_draw_badge();
	for (int y = 0; y < BOOT_LOGO_BADGE_H; y++) {
		for (int x = 0; x < BOOT_LOGO_BADGE_W; x++) {
			if (status_badge[y][x] == PIX6_LOGO_BORDER) {
				status_badge[y][x] = PIX6_WHITE;
			} else if (status_badge[y][x] == PIX6_LOGO_BG) {
				status_badge[y][x] = PIX6_BLUE; /* visible plate */
			}
		}
	}
	char buf[BOOT_LOGO_NCHARS + 1];
	uint n = 0;
	for (; text[n] && n < BOOT_LOGO_NCHARS; n++) {
		buf[n] = text[n];
	}
	buf[n] = 0;
	logo_draw_string(BOOT_LOGO_PAD_X, BOOT_LOGO_PAD_Y, buf, PIX6_WHITE);
	logo_glyph_dst = boot_logo_badge;
	uint32_t until = time_us_32() + (uint32_t)STATUS_OSD_MS * 1000u;
	status_osd_deadline_us = until;
	__dmb();
	status_osd_active = true;
	__dmb();
}

bool status_osd_is_active(void)
{
	return status_osd_active || menu_osd_active;
}

bool status_osd_menu_is_active(void)
{
	return menu_osd_active;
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

/* Prebuilt chamfer+blue plate (no glyphs). Built once so open is memcpy+glyphs. */
static uint8_t menu_plate_template[BOOT_LOGO_BADGE_H][BOOT_LOGO_BADGE_W];
static bool menu_plate_template_ready;

static void status_osd_ensure_menu_plate_template(void)
{
	if (menu_plate_template_ready) {
		return;
	}
	memset(menu_plate_template, BOOT_LOGO_TRANSPARENT, sizeof(menu_plate_template));
	logo_glyph_dst = menu_plate_template;
	logo_draw_max_h = BOOT_LOGO_BADGE_H;
	logo_draw_badge();
	status_osd_paint_plate(menu_plate_template, BOOT_LOGO_BADGE_H);
	logo_glyph_dst = boot_logo_badge;
	menu_plate_template_ready = true;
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

	logo_glyph_dst = menu_badge;
	logo_draw_max_h = BOOT_LOGO_BADGE_H;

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

	logo_draw_max_h = BOOT_LOGO_BADGE_H;
	logo_glyph_dst = boot_logo_badge;
	status_osd_active = false;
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
	status_osd_active = false;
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
		/* Full badge off-screen (~3 KiB memcpy + glyphs); still not compositing.
		 * One quiet vblank of work, then next blank is flag-only publish. */
		status_osd_ensure_menu_plate_template();
		memcpy(menu_badge, menu_plate_template, sizeof(menu_badge));
		logo_glyph_dst = menu_badge;
		logo_draw_max_h = BOOT_LOGO_BADGE_H;
		logo_draw_string(BOOT_LOGO_PAD_X, BOOT_LOGO_PAD_Y, menu_osd_open_buf, PIX6_WHITE);
		memcpy(menu_osd_last, menu_osd_open_buf, sizeof(menu_osd_last));
		logo_draw_max_h = BOOT_LOGO_BADGE_H;
		logo_glyph_dst = boot_logo_badge;
		menu_badge_ready = true;
		menu_osd_open_phase = MENU_OSD_OPEN_PUBLISH;
		__dmb();
		return false;

	case MENU_OSD_OPEN_PUBLISH:
		/* Enable composite only here (caller must be in vblank, not mid-line). */
		status_osd_active = false;
		__dmb();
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
	status_osd_active = false;
	menu_osd_open_phase = MENU_OSD_OPEN_IDLE;
	__dmb();
}

/* Chamfer inset for row y: opaque span [lo, BOOT_LOGO_BADGE_W - lo). */
static inline uint16_t menu_osd_chamfer_lo(uint16_t row)
{
	const int c = BOOT_LOGO_CHAMFER;
	const int h = BOOT_LOGO_BADGE_H;
	int y = (int)row;
	int a = c - y;
	int b = c - (h - 1 - y);
	int lo = 0;
	if (a > lo) lo = a;
	if (b > lo) lo = b;
	if (lo < 0) lo = 0;
	return (uint16_t)lo;
}

void __not_in_flash_func(status_osd_composite_scanline)(uint8_t *dst, uint16_t vis_y, uint16_t width)
{
	const uint8_t *src_row;
	uint16_t badge_h;

	if (menu_osd_active) {
		badge_h = BOOT_LOGO_BADGE_H;
		if (vis_y < STATUS_OSD_Y) {
			return;
		}
		uint16_t row = (uint16_t)(vis_y - STATUS_OSD_Y);
		if (row >= badge_h) {
			return;
		}
		src_row = menu_badge[row];
		/* Menu plate is opaque inside chamfer: one memcpy, no per-pixel test.
		 * Keeps bright-path OSD cost off the TMDS cliff. */
		const uint16_t x0 = BOOT_LOGO_MARGIN_X;
		if (x0 >= width) {
			return;
		}
		uint16_t lo = menu_osd_chamfer_lo(row);
		uint16_t hi = (uint16_t)(BOOT_LOGO_BADGE_W - lo);
		if (hi <= lo) {
			return;
		}
		uint16_t n = (uint16_t)(hi - lo);
		if ((uint32_t)x0 + lo + n > width) {
			if ((uint32_t)x0 + lo >= width) {
				return;
			}
			n = (uint16_t)(width - x0 - lo);
		}
		memcpy(dst + x0 + lo, src_row + lo, n);
		return;
	} else if (status_osd_active) {
		__dmb();
		uint32_t until = status_osd_deadline_us;
		if ((int32_t)(time_us_32() - until) >= 0) {
			status_osd_active = false;
			__dmb();
			return;
		}
		badge_h = BOOT_LOGO_BADGE_H;
		if (vis_y < STATUS_OSD_Y) {
			return;
		}
		uint16_t row = (uint16_t)(vis_y - STATUS_OSD_Y);
		if (row >= badge_h) {
			return;
		}
		src_row = status_badge[row];
	} else {
		return;
	}

	const uint16_t x0 = BOOT_LOGO_MARGIN_X;
	uint16_t n = BOOT_LOGO_BADGE_W;
	if ((uint32_t)x0 + n > width) {
		n = (width > x0) ? (uint16_t)(width - x0) : 0;
	}
	uint8_t *out = dst + x0;
	for (uint16_t x = 0; x < n; x++) {
		uint8_t p = src_row[x];
		if (p != BOOT_LOGO_TRANSPARENT) {
			out[x] = p;
		}
	}
}

