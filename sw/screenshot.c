/* OSD Screenshot: RGB222 framebuffer -> 24bpp BMP on FatFS/MSC.
 * Streaming batched row writes (no full 24bpp buffer). Off-path 2-bit expand.
 *
 * Large FIL + row buffers are BSS (not stack): screenshot_write_bmp was
 * ~1144B frame on a ~2KiB core0 SCRATCH stack, overflowing after f_open
 * and leaving a 0-length SHOT###.BMP with no "wrote" log.
 *
 * Rows are packed into a ~4 KiB BSS batch so FatFS can issue multi-sector
 * disk_write calls; flash_fat_write RMW-erases 4 KiB units, so fewer /
 * larger writes avoid re-erasing the same unit per 512 B sector.
 *
 * Expand modes (both 24bpp BMP):
 *   SHIFT6    - channel << 6  -> 0x00/0x40/0x80/0xC0
 *   REPLICATE - bit replicate -> 0x00/0x55/0xAA/0xFF
 *
 * While writing, pump dvi_poll_dim_encode via flash_fat keepalive so core0
 * does not starve TMDS between erase/program units (screenshot runs inside
 * pad_apply on the encode hot path). Erase still IRQ-masks for tens of ms
 * (underrun inevitable) - underrun colour is forced black during the dump,
 * then dvi_sms_recover_after_flash clears sticky late_scanline red. */

#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#include "pico/stdlib.h"
#include "hardware/irq.h"

#include "ff.h"
#include "flash_fat.h"
#include "dvi_sms.h"
#include "main.h"
#include "screenshot.h"

/* Off-mode identity ramp: 00->0x00, 01->0x55, 10->0xAA, 11->0xFF. */
static const uint8_t rgb222_expand_replicate[4] = { 0x00u, 0x55u, 0xAAu, 0xFFu };
/* Raw 6-bit look: 00->0x00, 01->0x40, 10->0x80, 11->0xC0. */
static const uint8_t rgb222_expand_shift6[4] = { 0x00u, 0x40u, 0x80u, 0xC0u };

/* BSS: keep FatFS + row expand off the tiny core0 stack.
 * 4 KiB matches flash erase unit / FatFS multi-sector sweet spot.
 * 320*3=960 row => 4 rows/batch (3840 B used). */
#define SHOT_BATCH_BYTES 4096u

static FIL s_shot_fil;
static uint8_t s_shot_batch[SHOT_BATCH_BYTES];
static uint8_t s_shot_hdr[54];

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
		snprintf(name, name_len, "SHOT%03u.BMP", i); /* 8.3: SHOT000.BMP .. SHOT999.BMP */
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
	printf("%s: no free SHOT###.BMP slot\n", __func__);
	return false;
}

/* Pack classic BITMAPFILEHEADER (14) + BITMAPINFOHEADER (40), little-endian. */
static void shot_fill_headers(uint8_t *hdr, uint16_t width, uint16_t height,
	uint32_t image_bytes)
{
	uint32_t file_size = 14u + 40u + image_bytes;
	memset(hdr, 0, 54);
	/* BITMAPFILEHEADER */
	hdr[0] = 'B';
	hdr[1] = 'M';
	hdr[2] = (uint8_t)(file_size);
	hdr[3] = (uint8_t)(file_size >> 8);
	hdr[4] = (uint8_t)(file_size >> 16);
	hdr[5] = (uint8_t)(file_size >> 24);
	/* bfOffBits = 54 */
	hdr[10] = 54;
	/* BITMAPINFOHEADER */
	hdr[14] = 40; /* biSize */
	hdr[18] = (uint8_t)(width);
	hdr[19] = (uint8_t)(width >> 8);
	/* biHeight positive = bottom-up */
	hdr[22] = (uint8_t)(height);
	hdr[23] = (uint8_t)(height >> 8);
	hdr[26] = 1;  /* biPlanes */
	hdr[28] = 24; /* biBitCount */
	hdr[34] = (uint8_t)(image_bytes);
	hdr[35] = (uint8_t)(image_bytes >> 8);
	hdr[36] = (uint8_t)(image_bytes >> 16);
	hdr[37] = (uint8_t)(image_bytes >> 24);
}

bool screenshot_write_bmp(const uint8_t *fb, uint16_t width, uint16_t height,
	screenshot_expand_t expand, char *name_out, size_t name_out_len)
{
	if (!fb || width == 0u || height == 0u) {
		printf("%s: bad args\n", __func__);
		return false;
	}

	const uint8_t *exp = (expand == SCREENSHOT_EXPAND_SHIFT6)
		? rgb222_expand_shift6 : rgb222_expand_replicate;

	/* Row stride padded to 4 bytes (320*3 = 960 already aligned). */
	uint32_t row_bytes = ((uint32_t)width * 3u + 3u) & ~3u;
	uint32_t image_bytes = row_bytes * (uint32_t)height;
	uint32_t rows_per_batch = SHOT_BATCH_BYTES / row_bytes;
	if (rows_per_batch == 0u) {
		printf("%s: row_bytes %lu > batch %u\n", __func__,
			(unsigned long)row_bytes, (unsigned)SHOT_BATCH_BYTES);
		return false;
	}

	printf("%s: start %ux%u expand=%s\n", __func__,
		(unsigned)width, (unsigned)height,
		(expand == SCREENSHOT_EXPAND_SHIFT6) ? "shift6" : "replicate");

	bool owned = false;
	if (!shot_mount_writable(&owned)) {
		printf("%s: FatFS unavailable\n", __func__);
		return false;
	}

	/* IRQ-masked flash while DVI still runs (no lockout victim on core1).
	 * Erase stalls still underrun TMDS - show black not sticky red.
	 * Mask USB on core0 for the whole dump: a tens-of-ms erase with IRQs
	 * off makes the host re-enumerate; on restore TinyUSB dcd_edpt_open
	 * hard_asserts (DPRAM) - seen as "*** PANIC *** Hard assert" right
	 * after f_open / first sector write. */
	dvi_set_underrun_rgb(0, 0, 0);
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

	/* FA_CREATE_ALWAYS: match save_config; replaces a prior 0-byte failed attempt. */
	FRESULT fr = f_open(&s_shot_fil, name, FA_WRITE | FA_CREATE_ALWAYS);
	if (fr != FR_OK) {
		printf("%s: f_open(%s) fr=%d\n", __func__, name, (int)fr);
		goto out_unmount;
	}
	shot_pump_dvi();

	shot_fill_headers(s_shot_hdr, width, height, image_bytes);
	UINT bw = 0;
	fr = f_write(&s_shot_fil, s_shot_hdr, 54, &bw);
	if (fr != FR_OK || bw != 54u) {
		printf("%s: header write fr=%d bw=%u\n", __func__, (int)fr, (unsigned)bw);
		f_close(&s_shot_fil);
		f_unlink(name);
		goto out_unmount;
	}
	shot_pump_dvi();

	/* Bottom-up BMP: pack several rows into s_shot_batch, one f_write per batch. */
	uint32_t batch_rows = 0;
	uint32_t batch_bytes = 0;
	memset(s_shot_batch, 0, sizeof(s_shot_batch));

	for (int y = (int)height - 1; y >= 0; y--) {
		const uint8_t *src = fb + (uint32_t)y * (uint32_t)width;
		uint8_t *dst = s_shot_batch + batch_bytes;
		for (uint16_t x = 0; x < width; x++) {
			uint8_t p = src[x];
			uint8_t b = exp[p & 3u];
			uint8_t g = exp[(p >> 2) & 3u];
			uint8_t r = exp[(p >> 4) & 3u];
			*dst++ = b;
			*dst++ = g;
			*dst++ = r;
		}
		/* Clear any BMP row padding beyond width*3 (already zeroed at start /
		 * after each flush; keep for non-960 strides). */
		if (row_bytes > (uint32_t)width * 3u) {
			memset(dst, 0, row_bytes - (uint32_t)width * 3u);
		}
		batch_rows++;
		batch_bytes += row_bytes;

		if (batch_rows >= rows_per_batch || y == 0) {
			bw = 0;
			fr = f_write(&s_shot_fil, s_shot_batch, (UINT)batch_bytes, &bw);
			if (fr != FR_OK || bw != (UINT)batch_bytes) {
				printf("%s: batch y=%d write fr=%d bw=%u/%lu\n", __func__,
					y, (int)fr, (unsigned)bw, (unsigned long)batch_bytes);
				f_close(&s_shot_fil);
				f_unlink(name);
				goto out_unmount;
			}
			batch_rows = 0;
			batch_bytes = 0;
			memset(s_shot_batch, 0, rows_per_batch * row_bytes);
			shot_pump_dvi();
		}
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

	printf("%s: wrote %s (%ux%u 24bpp, %lu bytes pixels)\n", __func__,
		name, (unsigned)width, (unsigned)height, (unsigned long)image_bytes);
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

	/* Hard reset bright/dim queues + late_scanline so live FB returns (not red). */
	extern struct dvi_inst dvi0;
	bool recovered = dvi_sms_recover_after_flash(&dvi0, IMAGE_DATA);
	if (!recovered) {
		printf("%s: encode recover failed\n", __func__);
	}
	/* Leave underrun black; pad_apply arms frame hold then restores red. */
	dvi_set_underrun_rgb(0, 0, 0);

	if (!ok) {
		printf("%s: FAILED\n", __func__);
	}
	return ok;
}
