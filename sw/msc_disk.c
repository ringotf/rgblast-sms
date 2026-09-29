/*
 * TinyUSB MSC — single LUN backed by onboard flash FatFS (flash_fat).
 */
#include <string.h>
#include <stdio.h>

#include "tusb.h"
#include "flash_fat.h"
#include "usb_mode.h"

static bool s_ejected;

#if CFG_TUD_MSC

void tud_mount_cb(void)
{
}

void tud_umount_cb(void)
{
}

uint8_t tud_msc_get_maxlun_cb(void)
{
	return 1;
}

void tud_msc_inquiry_cb(uint8_t lun, uint8_t vendor_id[8], uint8_t product_id[16],
	uint8_t product_rev[4])
{
	(void)lun;
	memcpy(vendor_id, "RGBlast", 7);
	memcpy(product_id, "SMS Storage", 11);
	memcpy(product_rev, "1.0", 3);
}

bool tud_msc_test_unit_ready_cb(uint8_t lun)
{
	(void)lun;
	if (s_ejected) {
		return false;
	}
	return flash_fat_sector_count() > 0;
}

void tud_msc_capacity_cb(uint8_t lun, uint32_t *block_count, uint16_t *block_size)
{
	(void)lun;
	*block_count = flash_fat_sector_count();
	*block_size = 512;
}

bool tud_msc_start_stop_cb(uint8_t lun, uint8_t power_condition, bool start, bool load_eject)
{
	(void)lun;
	(void)power_condition;
	if (load_eject) {
		s_ejected = !start;
	}
	return true;
}

/* TinyUSB may pass a partial block (offset != 0), especially for metadata
 * requests.  The flash backend is sector based, so preserve the untouched
 * bytes at either end instead of silently treating offset as zero. */
static int msc_read_bytes(uint32_t lba, uint32_t offset, uint8_t *dst, uint32_t len)
{
	while (len) {
		if (offset == 0 && len >= 512) {
			uint32_t nsec = len / 512;
			if (flash_fat_read(lba, dst, nsec) != 0) {
				return -1;
			}
			lba += nsec;
			dst += nsec * 512;
			len -= nsec * 512;
			continue;
		}

		uint8_t sector[512];
		uint32_t n = 512 - offset;
		if (n > len) {
			n = len;
		}
		if (flash_fat_read(lba, sector, 1) != 0) {
			return -1;
		}
		memcpy(dst, sector + offset, n);
		dst += n;
		len -= n;
		lba++;
		offset = 0;
	}
	return 0;
}

static int msc_write_bytes(uint32_t lba, uint32_t offset, const uint8_t *src, uint32_t len)
{
	while (len) {
		if (offset == 0 && len >= 512) {
			uint32_t nsec = len / 512;
			if (flash_fat_write(lba, src, nsec) != 0) {
				return -1;
			}
			lba += nsec;
			src += nsec * 512;
			len -= nsec * 512;
			continue;
		}

		uint8_t sector[512];
		uint32_t n = 512 - offset;
		if (n > len) {
			n = len;
		}
		if (flash_fat_read(lba, sector, 1) != 0) {
			return -1;
		}
		memcpy(sector + offset, src, n);
		if (flash_fat_write(lba, sector, 1) != 0) {
			return -1;
		}
		src += n;
		len -= n;
		lba++;
		offset = 0;
	}
	return 0;
}

int32_t tud_msc_read10_cb(uint8_t lun, uint32_t lba, uint32_t offset, void *buffer,
	uint32_t bufsize)
{
	(void)lun;
	if (s_ejected || !bufsize || offset >= 512) {
		return -1;
	}
	if (msc_read_bytes(lba, offset, (uint8_t *)buffer, bufsize) != 0) {
		return -1;
	}
	return (int32_t)bufsize;
}

bool tud_msc_is_writable_cb(uint8_t lun)
{
	(void)lun;
	return !s_ejected && flash_fat_is_writable();
}

int32_t tud_msc_write10_cb(uint8_t lun, uint32_t lba, uint32_t offset, uint8_t *buffer,
	uint32_t bufsize)
{
	(void)lun;
	if (s_ejected || !bufsize || offset >= 512) {
		return -1;
	}
	if (msc_write_bytes(lba, offset, buffer, bufsize) != 0) {
		return -1;
	}
	return (int32_t)bufsize;
}

int32_t tud_msc_scsi_cb(uint8_t lun, uint8_t const scsi_cmd[16], void *buffer,
	uint16_t bufsize)
{
	(void)scsi_cmd;
	(void)buffer;
	(void)bufsize;
	tud_msc_set_sense(lun, SCSI_SENSE_ILLEGAL_REQUEST, 0x20, 0x00);
	return -1;
}

#endif /* CFG_TUD_MSC */
