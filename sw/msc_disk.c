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

int32_t tud_msc_read10_cb(uint8_t lun, uint32_t lba, uint32_t offset, void *buffer,
	uint32_t bufsize)
{
	(void)lun;
	(void)offset;
	if (s_ejected || !bufsize || (bufsize % 512)) {
		return -1;
	}
	if (flash_fat_read(lba, (uint8_t *)buffer, bufsize / 512) != 0) {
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
	(void)offset;
	if (s_ejected || !bufsize || (bufsize % 512)) {
		return -1;
	}
	if (flash_fat_write(lba, buffer, bufsize / 512) != 0) {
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
