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

#define FLASH_FAT_RESERVE   0x100000u
#define FLASH_FAT_SECTOR    512u
#define FLASH_ERASE_SIZE    4096u

static uint32_t s_flash_size;
static uint32_t s_sector_count;
static bool s_writable = true;
static bool s_mounted;
static bool s_direct_program;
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
	/* DVI-paused persist: core1 is in a RAM tight_loop without
	 * flash_safe_execute_core_init - use IRQ-masked direct program. */
	if (s_direct_program) {
		uint32_t ints = save_and_disable_interrupts();
		flash_range_erase(offset, len);
		flash_range_program(offset, data, len);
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

	uint8_t tx[4] = { 0x9F, 0, 0, 0 };
	uint8_t rx[4] = { 0 };

	uint32_t ints = save_and_disable_interrupts();
	flash_do_cmd(tx, rx, 4);
	restore_interrupts(ints);

	uint8_t dens = rx[3];
	uint32_t size = 0;
	// JEDEC density: 0x15=2MB ... 0x18=16MB (also 1<<dens when 10..26).
	switch (dens) {
	case 0x15: size = 2u * 1024u * 1024u; break;
	case 0x16: size = 4u * 1024u * 1024u; break;
	case 0x17: size = 8u * 1024u * 1024u; break;
	case 0x18: size = 16u * 1024u * 1024u; break;
	default:
		if (dens >= 10 && dens <= 26) {
			size = 1u << dens;
		}
		break;
	}
	if (size < FLASH_FAT_RESERVE + FLASH_ERASE_SIZE) {
		size = 2u * 1024u * 1024u; // fallback
	}
	s_flash_size = size;

	uint32_t usable = size - FLASH_FAT_RESERVE;
	usable &= ~(FLASH_ERASE_SIZE - 1u);
	s_sector_count = usable / FLASH_FAT_SECTOR;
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
	}
	return 0;
}

bool flash_fat_mount(bool writable)
{
	flash_fat_detect_size();
	s_writable = writable;
	FRESULT fr = f_mount(&s_fs, "0:", 1);
	s_mounted = (fr == FR_OK);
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

	if (flash_fat_mount(true)) {
		return true;
	}

	flash_fat_unmount();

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
