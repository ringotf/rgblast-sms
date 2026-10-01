#include <string.h>
#include <stdlib.h>
#include <stdio.h>

#include "pico/stdlib.h"
#include "pico/flash.h"
#include "hardware/flash.h"
#include "hardware/sync.h"

#include "ff.h"
#include "diskio.h"
#include "flash_fat.h"

/*
 * Flash layout on a 16 MiB chip (PICO_FLASH_SIZE_BYTES = 0x1000000):
 *   [0x000000, 0x100000)  firmware (+ legacy config sector @ 0xFF000)
 *   [0x100000, 0x600000)  reserved spare / buffers (not FatFS)
 *   [0x600000, 0x1000000) FatFS / USB MSC ~10 MiB usable
 *
 * FLASH_FAT_RESERVE is the absolute flash offset of LBA 0. Cap all sizes at
 * PICO_FLASH_SIZE_BYTES (linker + flash_range_* hard_assert limit).
 */
#define FLASH_FAT_RESERVE   0x600000u /* 6 MiB -> ~10 MiB FAT on 16 MiB */
#define FLASH_FAT_SECTOR    512u
#define FLASH_ERASE_SIZE    4096u

#ifndef PICO_FLASH_SIZE_BYTES
#define PICO_FLASH_SIZE_BYTES (16u * 1024u * 1024u)
#endif

static uint32_t s_flash_size;
static uint32_t s_sector_count;
static bool s_writable = true;
static bool s_mounted;
static bool s_direct_program;
static flash_fat_keepalive_fn s_keepalive;
static FATFS s_fs;

/*
 * Dedicated 4 KiB erase-sector RMW scratch (BSS, not IMAGE_DATA overlay).
 * MSC / FatFS partial-sector writes must not tear the frame.
 * BSS cost offset elsewhere (blend_lut removed; intensity LUTs collapsed)
 * so DVI_N_TMDS_BUFFERS=6 still fits in the remaining heap after dvi_init.
 */
static uint8_t s_sector_scratch[FLASH_ERASE_SIZE] __attribute__((aligned(4)));

static uint8_t *rmw_buf(void)
{
	return s_sector_scratch;
}

static void flash_keepalive(void)
{
	if (s_keepalive) {
		s_keepalive();
	}
}

/* SDK flash_range_* hard_assert(flash_offs + count <= PICO_FLASH_SIZE_BYTES).
 * JEDEC can report a larger chip than the board header allows; refuse here
 * with a file:line print instead of "*** PANIC *** Hard assert". */
static bool flash_offs_ok(uint32_t offset, uint32_t len, const char *op, int line)
{
	uint32_t end = offset + len;
	if (len == 0u || end < offset || end > (uint32_t)PICO_FLASH_SIZE_BYTES) {
		printf("flash_fat.c:%d HARD_ASSERT avoid: %s off=0x%lx len=0x%lx end=0x%lx lim=0x%x\n",
			line, op,
			(unsigned long)offset, (unsigned long)len,
			(unsigned long)end, (unsigned)PICO_FLASH_SIZE_BYTES);
		return false;
	}
	return true;
}

struct erase_params {
	uint32_t offset;
	uint32_t len;
};

struct program_params {
	uint32_t offset;
	const uint8_t *data;
	uint32_t len;
};

static void __not_in_flash_func(safe_erase_cb)(void *param)
{
	struct erase_params *e = (struct erase_params *)param;
	flash_range_erase(e->offset, e->len);
}

static void __not_in_flash_func(safe_program_cb)(void *param)
{
	struct program_params *p = (struct program_params *)param;
	flash_range_program(p->offset, p->data, p->len);
}

static int flash_erase_program(uint32_t offset, const uint8_t *data, uint32_t len)
{
	if (!flash_offs_ok(offset, len, "erase+program", __LINE__)) {
		return PICO_ERROR_INVALID_ARG;
	}

	/* Screenshot / live-DVI persist: core1 has no flash_safe_execute_core_init.
	 * IRQ-mask only around each flash op; erase alone is tens of ms and starves
	 * core0 dim encode -> TMDS underrun (red). Split erase vs program so
	 * keepalive can pump dvi_poll_dim_encode between units.
	 *
	 * Do NOT keepalive between every 256 B page: shot_pump was 16x dim polls
	 * nested under FatFS+f_write on a ~2 KiB core0 stack and could corrupt
	 * the next flash_range_* args into the SDK hard_assert. One keepalive
	 * after erase (long stall) and one after the program burst is enough;
	 * IRQs are restored between pages so core1 DMA still runs. */
	if (s_direct_program) {
		/* Hold core0 IRQs across erase + program + keepalive for this unit.
		 * Restoring after erase (tens of ms) lets USB re-enumerate and hit
		 * TinyUSB dcd_edpt_open hard_assert (DPRAM). Dim keepalive is polled
		 * (no core0 IRQ needed); core1 DVI DMA IRQs are independent.
		 * Screenshot also masks USBCTRL_IRQ for the whole dump. */
		uint32_t ints = save_and_disable_interrupts();
		flash_range_erase(offset, len);
		/* IRQs still masked: pump dim encode before page program. */
		flash_keepalive();

		for (uint32_t off = 0; off < len; off += FLASH_PAGE_SIZE) {
			uint32_t n = len - off;
			if (n > FLASH_PAGE_SIZE) {
				n = FLASH_PAGE_SIZE;
			}
			if (!flash_offs_ok(offset + off, n, "program", __LINE__)) {
				restore_interrupts(ints);
				return PICO_ERROR_INVALID_ARG;
			}
			flash_range_program(offset + off, data + off, n);
		}
		flash_keepalive();
		restore_interrupts(ints);
		return PICO_OK;
	}

	struct erase_params e = { offset, len };
	int rc = flash_safe_execute(safe_erase_cb, &e, 2000);
	if (rc != PICO_OK) {
		return rc;
	}
	struct program_params p = { offset, data, len };
	return flash_safe_execute(safe_program_cb, &p, 2000);
}

uint32_t flash_fat_firmware_reserve(void)
{
	return FLASH_FAT_RESERVE;
}

uint32_t flash_fat_detect_size(void)
{
	if (s_flash_size) {
		return s_flash_size;
	}

	/* JEDEC RDID (0x9F) - same path as pico_gg_cart flash_map: capacity byte
	 * dens means size = 2^dens bytes (0x15=2MiB … 0x18=16MiB). */
	uint8_t tx[4] = { 0x9F, 0, 0, 0 };
	uint8_t rx[4] = { 0 };

	uint32_t ints = save_and_disable_interrupts();
	flash_do_cmd(tx, rx, 4);
	restore_interrupts(ints);

	uint8_t dens = rx[3];
	uint32_t size = 0;
	if (dens >= 10 && dens <= 26) {
		size = 1u << dens;
	}
	if (size == 0) {
		size = (uint32_t)PICO_FLASH_SIZE_BYTES;
		printf("flash_fat.c:%d JEDEC dens=0x%02x invalid (mfr=0x%02x type=0x%02x) - fallback 0x%lx\n",
			__LINE__, (unsigned)dens, (unsigned)rx[1], (unsigned)rx[2],
			(unsigned long)size);
	}
	/* Cap to board/SDK/linker limit: flash_range_* hard_asserts past this. */
	if (size > (uint32_t)PICO_FLASH_SIZE_BYTES) {
		printf("flash_fat.c:%d JEDEC size 0x%lx > PICO_FLASH_SIZE 0x%x (dens=0x%02x) - capping\n",
			__LINE__, (unsigned long)size, (unsigned)PICO_FLASH_SIZE_BYTES,
			(unsigned)dens);
		size = (uint32_t)PICO_FLASH_SIZE_BYTES;
	}
	s_flash_size = size;

	if (size <= FLASH_FAT_RESERVE) {
		printf("flash_fat.c:%d chip 0x%lx too small for FAT reserve 0x%x - no MSC\n",
			__LINE__, (unsigned long)size, (unsigned)FLASH_FAT_RESERVE);
		s_sector_count = 0;
		return s_flash_size;
	}

	uint32_t usable = size - FLASH_FAT_RESERVE;
	usable &= ~(FLASH_ERASE_SIZE - 1u);
	s_sector_count = usable / FLASH_FAT_SECTOR;
	printf("flash_fat: JEDEC dens=0x%02x chip=%luKiB FAT@0x%x sectors=%lu (~%luKiB)\n",
		(unsigned)dens,
		(unsigned long)(size / 1024u),
		(unsigned)FLASH_FAT_RESERVE,
		(unsigned long)s_sector_count,
		(unsigned long)(usable / 1024u));
	return s_flash_size;
}

uint32_t flash_fat_base_offset(void)
{
	return FLASH_FAT_RESERVE;
}

uint32_t flash_fat_sector_count(void)
{
	if (!s_sector_count) {
		flash_fat_detect_size();
	}
	return s_sector_count;
}

void flash_fat_set_writable(bool writable)
{
	s_writable = writable;
}

bool flash_fat_is_writable(void)
{
	return s_writable;
}

void flash_fat_set_direct_program(bool direct)
{
	s_direct_program = direct;
}

void flash_fat_set_keepalive(flash_fat_keepalive_fn fn)
{
	s_keepalive = fn;
}

bool flash_fat_is_mounted(void)
{
	return s_mounted;
}

int flash_fat_disk_init(void)
{
	(void)flash_fat_detect_size();
	return 0;
}

int flash_fat_disk_status(void)
{
	int st = 0;
	if (!s_sector_count) {
		st |= STA_NOINIT;
	}
	if (!s_writable) {
		st |= STA_PROTECT;
	}
	return st;
}

int flash_fat_read(uint32_t lba, uint8_t *buf, uint32_t count)
{
	uint32_t nsec = flash_fat_sector_count();
	if (lba + count > nsec) {
		return -1;
	}
	const uint8_t *src = (const uint8_t *)(XIP_BASE + FLASH_FAT_RESERVE + lba * FLASH_FAT_SECTOR);
	memcpy(buf, src, count * FLASH_FAT_SECTOR);
	return 0;
}

int flash_fat_write(uint32_t lba, const uint8_t *buf, uint32_t count)
{
	if (!s_writable) {
		return -1;
	}
	uint32_t nsec = flash_fat_sector_count();
	if (lba + count > nsec) {
		printf("flash_fat.c:%d write LBA past volume lba=%lu count=%lu nsec=%lu\n",
			__LINE__, (unsigned long)lba, (unsigned long)count,
			(unsigned long)nsec);
		return -1;
	}

	// RMW whole erase units covering [lba, lba+count).
	uint32_t byte0 = lba * FLASH_FAT_SECTOR;
	uint32_t byte1 = (lba + count) * FLASH_FAT_SECTOR;
	uint32_t erase0 = byte0 & ~(FLASH_ERASE_SIZE - 1u);
	uint32_t erase1 = (byte1 + FLASH_ERASE_SIZE - 1u) & ~(FLASH_ERASE_SIZE - 1u);

	uint8_t *rmw = rmw_buf();
	if (!rmw) {
		return -1;
	}

	uint32_t src_off = 0;
	for (uint32_t eoff = erase0; eoff < erase1; eoff += FLASH_ERASE_SIZE) {
		uint32_t abs = FLASH_FAT_RESERVE + eoff;
		if (!flash_offs_ok(abs, FLASH_ERASE_SIZE, "fat_write", __LINE__)) {
			return -1;
		}
		memcpy(rmw, (const void *)(XIP_BASE + abs), FLASH_ERASE_SIZE);

		uint32_t seg0 = (byte0 > eoff) ? byte0 : eoff;
		uint32_t seg1 = (byte1 < eoff + FLASH_ERASE_SIZE) ? byte1 : (eoff + FLASH_ERASE_SIZE);
		if (seg1 > seg0) {
			uint32_t n = seg1 - seg0;
			memcpy(rmw + (seg0 - eoff), buf + src_off, n);
			src_off += n;
		}

		if (flash_erase_program(abs, rmw, FLASH_ERASE_SIZE) != PICO_OK) {
			return -1;
		}
		/* Between erase units (multi-sector writes): let DVI encode catch up. */
		flash_keepalive();
	}
	return 0;
}

/* Soft-fail BPB vs current volume size:
 *  - tot > nsec: older uncapped JEDEC mkfs (would touch past flash) -> remake
 *  - tot < nsec: capacity grew (e.g. 1 MiB -> 10 MiB); FAT does not auto-expand -> remake
 * Exact match required so ensure_formatted can reformat on mismatch. */
static bool fat_bpb_matches_volume(void)
{
	uint8_t bpb[FLASH_FAT_SECTOR];
	if (flash_fat_read(0, bpb, 1) != 0) {
		return false;
	}
	uint32_t tot16 = (uint32_t)bpb[19] | ((uint32_t)bpb[20] << 8);
	uint32_t tot32 = (uint32_t)bpb[32] | ((uint32_t)bpb[33] << 8) |
		((uint32_t)bpb[34] << 16) | ((uint32_t)bpb[35] << 24);
	uint32_t tot = tot16 ? tot16 : tot32;
	uint32_t nsec = flash_fat_sector_count();
	if (tot == 0u || nsec == 0u) {
		return false;
	}
	if (tot > nsec) {
		printf("flash_fat.c:%d BPB tot_sec=%lu > nsec=%lu (oversized FS) - need mkfs\n",
			__LINE__, (unsigned long)tot, (unsigned long)nsec);
		return false;
	}
	if (tot < nsec) {
		printf("flash_fat.c:%d BPB tot_sec=%lu < nsec=%lu (capacity grew; FAT does not auto-expand) - need mkfs\n",
			__LINE__, (unsigned long)tot, (unsigned long)nsec);
		return false;
	}
	return true;
}

bool flash_fat_mount(bool writable)
{
	flash_fat_detect_size();
	s_writable = writable;
	FRESULT fr = f_mount(&s_fs, "0:", 1);
	s_mounted = (fr == FR_OK);
	if (s_mounted && !fat_bpb_matches_volume()) {
		f_mount(NULL, "0:", 0);
		s_mounted = false;
		return false;
	}
	return s_mounted;
}

void flash_fat_unmount(void)
{
	if (s_mounted) {
		f_mount(NULL, "0:", 0);
		s_mounted = false;
	}
}

bool flash_fat_ensure_formatted(void)
{
	flash_fat_detect_size();
	s_writable = true;

	if (flash_fat_sector_count() == 0u) {
		printf("%s: no FatFS region (chip too small?)\n", __func__);
		return false;
	}

	if (flash_fat_mount(true)) {
		return true;
	}

	/* Mount failed or BPB size mismatch (undersized after capacity growth,
	 * or oversized past PICO_FLASH). Existing FAT is not expanded in place. */
	flash_fat_unmount();

	printf("%s: WARNING - reformatting FatFS @0x%x (~%lu KiB). "
		"Existing volume data is not preserved / does not auto-expand.\n",
		__func__,
		(unsigned)FLASH_FAT_RESERVE,
		(unsigned long)((flash_fat_sector_count() * FLASH_FAT_SECTOR) / 1024u));

	uint8_t work[FF_MAX_SS];
	MKFS_PARM opt = {
		.fmt = FM_FAT | FM_SFD,
		.n_fat = 1,
		.align = FLASH_ERASE_SIZE / FLASH_FAT_SECTOR,
		.n_root = 64,
		.au_size = 0,
	};
	FRESULT fr = f_mkfs("0:", &opt, work, sizeof(work));
	if (fr != FR_OK) {
		printf("%s: mkfs failed %d\n", __func__, (int)fr);
		return false;
	}
	if (!flash_fat_mount(true)) {
		printf("%s: remount after mkfs failed\n", __func__);
		return false;
	}
	f_setlabel("0:RGBLAST");
	return true;
}
