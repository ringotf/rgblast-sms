/* OSD Screenshot: RGB222 framebuffer -> indexed-8 PNG on FatFS/MSC.
 *
 * pngle/miniz in-tree is DECODE-only (MINIZ_NO_COMPRESSION). Enabling
 * tdefl would need a ~tens-of-KiB compressor state - too much with DVI
 * heap. Instead: tiny streaming encoder, zlib *stored* blocks (no
 * Huffman), no full-frame buffer.
 *
 * Format: 8bpp indexed PNG, 64-entry PLTE. FB bytes are palette indices
 * (RGB222 & 0x3F). Expand modes only colour the palette:
 *   SHIFT6    - channel << 6  -> 0x00/0x40/0x80/0xC0
 *   REPLICATE - bit replicate -> 0x00/0x55/0xAA/0xFF
 *
 * Why indexed not 24bpp PNG: store-compressed 24bpp ~= BMP size (~230 KiB
 * for 320x240). Indexed raw+filter0 ~= 77 KiB -> ~1/3 flash erase/program
 * cycles. Windows opens indexed PNG fine.
 *
 * BSS FIL + small batch (not stack): core0 SCRATCH is ~2 KiB.
 * Batch is one filtered row (512 >= 321) so shot BSS stays tiny; this TU is
 * XIP (.flashtext) so encoder .text/.rodata do not steal TMDS heap.
 * Framing / PLTE reuse the same batch - no second scratch buffer.
 *
 * Safety (kept from BMP path that fixed asserts/red):
 *   USBCTRL_IRQ masked for whole dump (TinyUSB dcd_edpt_open hard_assert)
 *   flash_fat keepalive -> dvi_poll_dim_encode between erase units
 *   underrun fill RED during dump (debug: DVI alive vs dead black). OSD
 *   "Saving..." uses dvi_sms_underrun_osd_arm(): precomputed TMDS strips so
 *   late lines still show text over red (empty_scanline_tmds alone is y-blind).
 *   dvi_sms_recover_after_flash after dump (retry/clear late)
 *
 * UART progress: ~every 25% of rows (not per-batch spam). */

#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#include "pico/stdlib.h"
#include "hardware/irq.h"

#include "ff.h"
#include "flash_fat.h"
#include "screenshot.h"

/* Avoid pulling libdvi/dvi.h (hardware/dma) into this XIP TU. */
struct dvi_inst;
void dvi_poll_dim_encode(uint8_t *scanbuf1);
bool dvi_sms_recover_after_flash(struct dvi_inst *inst, uint8_t *fb);
void dvi_set_underrun_rgb(uint8_t r, uint8_t g, uint8_t b);
extern uint8_t IMAGE_DATA[];

/* Off-mode identity ramp: 00->0x00, 01->0x55, 10->0xAA, 11->0xFF. */
static const uint8_t rgb222_expand_replicate[4] = { 0x00u, 0x55u, 0xAAu, 0xFFu };
/* Raw 6-bit look: 00->0x00, 01->0x40, 10->0x80, 11->0xC0. */
static const uint8_t rgb222_expand_shift6[4] = { 0x00u, 0x40u, 0x80u, 0xC0u };

/* PNG signature */
static const uint8_t png_sig[8] = {
	0x89u, 0x50u, 0x4Eu, 0x47u, 0x0Du, 0x0Au, 0x1Au, 0x0Au
};

/* BSS: keep FatFS + row expand off the tiny core0 stack.
 * Must fit one filtered row (1+320=321) and PLTE build (192). 512 leaves
 * ~3.8 KiB vs old 4 KiB+256 scratch for dvi_init TMDS heap. */
#define SHOT_BATCH_BYTES 512u
#define SHOT_PLTE_ENTRIES 64u
#if SHOT_BATCH_BYTES < (SHOT_PLTE_ENTRIES * 3u)
#error "SHOT_BATCH_BYTES must hold PLTE"
#endif

static FIL s_shot_fil;
static uint8_t s_shot_batch[SHOT_BATCH_BYTES];

static void shot_pump_dvi(void)
{
	/* Keep shallow: flash_fat may call this under FatFS+f_write on a ~2 KiB
	 * core0 stack. A few dim polls between erase units is enough; recover
	 * after the dump clears sticky late_scanline. Avoid 16x nesting that
	 * previously corrupted flash_range_* args into SDK hard_assert. */
	for (int i = 0; i < 4; i++) {
		dvi_poll_dim_encode(IMAGE_DATA);
	}
}

static bool shot_mount_writable(bool *owned_out)
{
	*owned_out = !flash_fat_is_mounted();
	if (!*owned_out) {
		flash_fat_set_writable(true);
		return true;
	}
	if (flash_fat_mount(true)) {
		return true;
	}
	printf("%s: FatFS mount failed - trying format\n", __func__);
	bool ok = flash_fat_ensure_formatted();
	if (!ok) {
		printf("%s: ensure_formatted failed\n", __func__);
	}
	return ok;
}

static bool shot_pick_name(char *name, size_t name_len)
{
	if (name_len < 13u) {
		printf("%s: name_len %u < 13\n", __func__, (unsigned)name_len);
		return false;
	}
	for (unsigned i = 0; i < 1000u; i++) {
		snprintf(name, name_len, "SHOT%03u.PNG", i); /* 8.3: SHOT000.PNG .. SHOT999.PNG */
		FILINFO fno;
		FRESULT fr = f_stat(name, &fno);
		if (fr == FR_NO_FILE) {
			return true;
		}
		if (fr != FR_OK) {
			printf("%s: f_stat(%s) fr=%d\n", __func__, name, (int)fr);
			return false;
		}
		shot_pump_dvi();
	}
	printf("%s: no free SHOT###.PNG slot\n", __func__);
	return false;
}

/* ---- CRC32 (PNG) + Adler-32 (zlib) ------------------------------------ */

static uint32_t shot_crc32_update(uint32_t crc, const uint8_t *data, size_t len)
{
	/* Bit-wise IEEE CRC-32; no 1 KiB table (RAM/XIP trade). */
	crc = ~crc;
	for (size_t i = 0; i < len; i++) {
		crc ^= data[i];
		for (int b = 0; b < 8; b++) {
			uint32_t mask = -(crc & 1u);
			crc = (crc >> 1) ^ (0xEDB88320u & mask);
		}
	}
	return ~crc;
}

static uint32_t shot_adler32_update(uint32_t adler, const uint8_t *data, size_t len)
{
	uint32_t s1 = adler & 0xffffu;
	uint32_t s2 = (adler >> 16) & 0xffffu;
	for (size_t i = 0; i < len; i++) {
		s1 += data[i];
		if (s1 >= 65521u) {
			s1 -= 65521u;
		}
		s2 += s1;
		if (s2 >= 65521u) {
			s2 -= 65521u;
		}
	}
	return (s2 << 16) | s1;
}

static void shot_be32(uint8_t *dst, uint32_t v)
{
	dst[0] = (uint8_t)(v >> 24);
	dst[1] = (uint8_t)(v >> 16);
	dst[2] = (uint8_t)(v >> 8);
	dst[3] = (uint8_t)(v);
}

static bool shot_fwrite(const void *data, UINT len)
{
	UINT bw = 0;
	FRESULT fr = f_write(&s_shot_fil, data, len, &bw);
	return (fr == FR_OK) && (bw == len);
}

/* Write one PNG chunk; data may be NULL when len==0. */
static bool shot_write_chunk(const char type[4], const uint8_t *data, uint32_t len)
{
	uint8_t hdr[8];
	shot_be32(hdr, len);
	hdr[4] = (uint8_t)type[0];
	hdr[5] = (uint8_t)type[1];
	hdr[6] = (uint8_t)type[2];
	hdr[7] = (uint8_t)type[3];
	if (!shot_fwrite(hdr, 8)) {
		return false;
	}
	uint32_t crc = shot_crc32_update(0, &hdr[4], 4);
	if (len) {
		if (!shot_fwrite(data, (UINT)len)) {
			return false;
		}
		crc = shot_crc32_update(crc, data, len);
	}
	uint8_t cbuf[4];
	shot_be32(cbuf, crc);
	return shot_fwrite(cbuf, 4);
}


/* Pack IHDR (13 bytes). */
static void shot_fill_ihdr(uint8_t *d, uint16_t width, uint16_t height)
{
	shot_be32(d + 0, (uint32_t)width);
	shot_be32(d + 4, (uint32_t)height);
	d[8] = 8; /* bit depth */
	d[9] = 3; /* colour type: indexed */
	d[10] = 0; /* compression */
	d[11] = 0; /* filter */
	d[12] = 0; /* interlace */
}

/* Build 64-entry RGB PLTE from expand table. */
static void shot_fill_plte(uint8_t *plte, const uint8_t *exp)
{
	for (uint32_t i = 0; i < SHOT_PLTE_ENTRIES; i++) {
		uint8_t r = exp[(i >> 4) & 3u];
		uint8_t g = exp[(i >> 2) & 3u];
		uint8_t b = exp[i & 3u];
		plte[i * 3u + 0u] = r;
		plte[i * 3u + 1u] = g;
		plte[i * 3u + 2u] = b;
	}
}

bool screenshot_write_bmp(const uint8_t *fb, uint16_t width, uint16_t height,
	screenshot_expand_t expand, char *name_out, size_t name_out_len)
{
	if (!fb || width == 0u || height == 0u) {
		printf("%s: bad args\n", __func__);
		return false;
	}
	/* Indexed filtered row must fit the batch (and LEN <= 65535). */
	uint32_t filt_row = 1u + (uint32_t)width;
	if (filt_row > SHOT_BATCH_BYTES || filt_row > 65535u) {
		printf("%s: filt_row %lu too large (batch %u)\n", __func__,
			(unsigned long)filt_row, (unsigned)SHOT_BATCH_BYTES);
		return false;
	}
	uint32_t rows_per_batch = SHOT_BATCH_BYTES / filt_row;
	if (rows_per_batch == 0u) {
		return false;
	}
	/* Pack uncompressed filtered rows in s_shot_batch; zlib store framing
	 * uses a tiny stack tmp so we do not need a second BSS scratch. */

	const uint8_t *exp = (expand == SCREENSHOT_EXPAND_SHIFT6)
		? rgb222_expand_shift6 : rgb222_expand_replicate;

	printf("%s: start %ux%u png-idx8 expand=%s batch=%lu rows\n", __func__,
		(unsigned)width, (unsigned)height,
		(expand == SCREENSHOT_EXPAND_SHIFT6) ? "shift6" : "replicate",
		(unsigned long)rows_per_batch);

	bool owned = false;
	if (!shot_mount_writable(&owned)) {
		printf("%s: FatFS unavailable\n", __func__);
		return false;
	}

	/* IRQ-masked flash while DVI still runs (no lockout victim on core1).
	 * Erase stalls still underrun some TMDS lines - RED fill for those so
	 * debug can tell DVI/TMDS alive vs dead black. OSD "Saving Screenshot..."
	 * stays on lines that still encode (caller keeps menu_osd_active + badge).
	 * Mask USB on core0 for the whole dump: a tens-of-ms erase with IRQs
	 * off makes the host re-enumerate; on restore TinyUSB dcd_edpt_open
	 * hard_asserts (DPRAM) - seen as "*** PANIC *** Hard assert" right
	 * after f_open / first sector write. */
	dvi_set_underrun_rgb(1, 0, 0);
	flash_fat_set_keepalive(shot_pump_dvi);
	flash_fat_set_direct_program(true);
	irq_set_enabled(USBCTRL_IRQ, false);
	shot_pump_dvi();

	char name[13];
	bool ok = false;
	if (!shot_pick_name(name, sizeof(name))) {
		goto out_unmount;
	}
	shot_pump_dvi();

	FRESULT fr = f_open(&s_shot_fil, name, FA_WRITE | FA_CREATE_ALWAYS);
	if (fr != FR_OK) {
		printf("%s: f_open(%s) fr=%d\n", __func__, name, (int)fr);
		goto out_unmount;
	}
	shot_pump_dvi();

	/* Signature */
	if (!shot_fwrite(png_sig, 8)) {
		printf("%s: sig write fail\n", __func__);
		f_close(&s_shot_fil);
		f_unlink(name);
		goto out_unmount;
	}

	/* IHDR - reuse batch (rows not packed yet) */
	shot_fill_ihdr(s_shot_batch, width, height);
	if (!shot_write_chunk("IHDR", s_shot_batch, 13u)) {
		printf("%s: IHDR fail\n", __func__);
		f_close(&s_shot_fil);
		f_unlink(name);
		goto out_unmount;
	}

	/* PLTE: 64 RGB entries into batch */
	shot_fill_plte(s_shot_batch, exp);
	if (!shot_write_chunk("PLTE", s_shot_batch, SHOT_PLTE_ENTRIES * 3u)) {
		printf("%s: PLTE fail\n", __func__);
		f_close(&s_shot_fil);
		f_unlink(name);
		goto out_unmount;
	}
	shot_pump_dvi();

	/* Stream filtered scanlines top-down as zlib stored blocks across
	 * one or more IDAT chunks (concatenated zlib stream). */
	uint32_t adler = 1u;
	bool zlib_hdr_done = false;
	uint32_t batch_rows = 0;
	uint32_t batch_bytes = 0;
	uint32_t rows_done = 0;
	uint32_t prog_step = (height >= 4u) ? (height / 4u) : 1u;
	uint32_t prog_next = prog_step;
	uint32_t file_bytes_est = 0; /* uncompressed filtered size for log */

	for (uint16_t y = 0; y < height; y++) {
		const uint8_t *src = fb + (uint32_t)y * (uint32_t)width;
		uint8_t *dst = s_shot_batch + batch_bytes;
		*dst++ = 0; /* filter None */
		for (uint16_t x = 0; x < width; x++) {
			*dst++ = (uint8_t)(src[x] & 0x3Fu);
		}
		batch_rows++;
		batch_bytes += filt_row;

		bool last_row = ((uint16_t)(y + 1u) == height);
		if (batch_rows >= rows_per_batch || last_row) {
			/* Build IDAT payload: [zlib hdr?] + store hdr + raw + [adler?]
			 * Store raw is s_shot_batch[0..batch_bytes). Framing on stack. */
			uint32_t store_len = batch_bytes;
			bool final_blk = last_row;
			uint32_t zprefix = (zlib_hdr_done ? 0u : 2u) + 5u;
			uint32_t zsuffix = final_blk ? 4u : 0u;
			uint32_t zlen = zprefix + store_len + zsuffix;
			uint8_t tmp[8];

			/* Write IDAT length + type, CRC over type+data as we go. */
			shot_be32(tmp, zlen);
			tmp[4] = 'I';
			tmp[5] = 'D';
			tmp[6] = 'A';
			tmp[7] = 'T';
			if (!shot_fwrite(tmp, 8)) {
				printf("%s: IDAT hdr fail y=%u\n", __func__, (unsigned)y);
				f_close(&s_shot_fil);
				f_unlink(name);
				goto out_unmount;
			}
			uint32_t crc = shot_crc32_update(0, &tmp[4], 4);

			/* zlib CMF/FLG once */
			if (!zlib_hdr_done) {
				tmp[0] = 0x78u;
				tmp[1] = 0x01u; /* no dict, check bits OK for 0x78 0x01 */
				if (!shot_fwrite(tmp, 2)) {
					f_close(&s_shot_fil);
					f_unlink(name);
					goto out_unmount;
				}
				crc = shot_crc32_update(crc, tmp, 2);
				zlib_hdr_done = true;
			}

			/* stored block header */
			tmp[0] = final_blk ? 0x01u : 0x00u; /* BFINAL, BTYPE=00 */
			tmp[1] = (uint8_t)(store_len);
			tmp[2] = (uint8_t)(store_len >> 8);
			tmp[3] = (uint8_t)(~store_len);
			tmp[4] = (uint8_t)((~store_len) >> 8);
			if (!shot_fwrite(tmp, 5)) {
				f_close(&s_shot_fil);
				f_unlink(name);
				goto out_unmount;
			}
			crc = shot_crc32_update(crc, tmp, 5);

			/* raw filtered rows */
			if (!shot_fwrite(s_shot_batch, (UINT)store_len)) {
				printf("%s: IDAT data fail y=%u\n", __func__, (unsigned)y);
				f_close(&s_shot_fil);
				f_unlink(name);
				goto out_unmount;
			}
			crc = shot_crc32_update(crc, s_shot_batch, store_len);
			adler = shot_adler32_update(adler, s_shot_batch, store_len);
			file_bytes_est += store_len;

			if (final_blk) {
				shot_be32(tmp, adler);
				if (!shot_fwrite(tmp, 4)) {
					f_close(&s_shot_fil);
					f_unlink(name);
					goto out_unmount;
				}
				crc = shot_crc32_update(crc, tmp, 4);
			}

			shot_be32(tmp, crc);
			if (!shot_fwrite(tmp, 4)) {
				f_close(&s_shot_fil);
				f_unlink(name);
				goto out_unmount;
			}

			rows_done += batch_rows;
			batch_rows = 0;
			batch_bytes = 0;

			while (rows_done >= prog_next && prog_next <= (uint32_t)height) {
				unsigned pct = (unsigned)((prog_next * 100u) / (uint32_t)height);
				printf("%s: %u%% (%lu/%u rows)\n", __func__, pct,
					(unsigned long)rows_done, (unsigned)height);
				prog_next += prog_step;
				if (prog_step == 0u) {
					break;
				}
			}
			shot_pump_dvi();
		}
	}

	/* IEND */
	if (!shot_write_chunk("IEND", NULL, 0)) {
		printf("%s: IEND fail\n", __func__);
		f_close(&s_shot_fil);
		f_unlink(name);
		goto out_unmount;
	}

	fr = f_sync(&s_shot_fil);
	if (fr != FR_OK) {
		printf("%s: f_sync fr=%d\n", __func__, (int)fr);
		f_close(&s_shot_fil);
		f_unlink(name);
		goto out_unmount;
	}
	shot_pump_dvi();

	FRESULT fc = f_close(&s_shot_fil);
	if (fc != FR_OK) {
		printf("%s: f_close fr=%d\n", __func__, (int)fc);
		f_unlink(name);
		goto out_unmount;
	}

	printf("%s: wrote %s (%ux%u idx8 PNG, ~%lu filt bytes, expand=%s)\n",
		__func__, name, (unsigned)width, (unsigned)height,
		(unsigned long)file_bytes_est,
		(expand == SCREENSHOT_EXPAND_SHIFT6) ? "shift6" : "replicate");
	if (name_out && name_out_len > 0u) {
		snprintf(name_out, name_out_len, "%s", name);
	}
	ok = true;

out_unmount:
	if (owned) {
		flash_fat_unmount();
	}
	flash_fat_set_direct_program(false);
	flash_fat_set_keepalive(NULL);
	irq_set_enabled(USBCTRL_IRQ, true);
	shot_pump_dvi();

	/* Hard reset bright/dim queues + late_scanline so live FB returns (not red).
	 * recover_after_flash disarms underrun OSD, retries / re-clears late. */
	extern struct dvi_inst dvi0;
	bool recovered = dvi_sms_recover_after_flash(&dvi0, IMAGE_DATA);
	if (!recovered) {
		printf("%s: encode recover failed - one more attempt\n", __func__);
		shot_pump_dvi();
		recovered = dvi_sms_recover_after_flash(&dvi0, IMAGE_DATA);
	}
	shot_pump_dvi();
	/* Keep underrun red (normal debug colour). Do not black-mask here -
	 * black empty_scanline_tmds was wiping OSD and looking like dead HDMI. */
	dvi_set_underrun_rgb(1, 0, 0);

	if (!ok) {
		printf("%s: FAILED\n", __func__);
	}
	return ok;
}