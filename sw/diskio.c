#include "diskio.h"
#include "flash_fat.h"

DSTATUS disk_initialize(BYTE pdrv)
{
	(void)pdrv;
	if (flash_fat_disk_init() != 0) {
		return STA_NOINIT;
	}
	return (DSTATUS)flash_fat_disk_status();
}

DSTATUS disk_status(BYTE pdrv)
{
	(void)pdrv;
	return (DSTATUS)flash_fat_disk_status();
}

DRESULT disk_read(BYTE pdrv, BYTE *buff, LBA_t sector, UINT count)
{
	(void)pdrv;
	if (flash_fat_read((uint32_t)sector, buff, count) != 0) {
		return RES_ERROR;
	}
	return RES_OK;
}

DRESULT disk_write(BYTE pdrv, const BYTE *buff, LBA_t sector, UINT count)
{
	(void)pdrv;
	if (!flash_fat_is_writable()) {
		return RES_WRPRT;
	}
	if (flash_fat_write((uint32_t)sector, buff, count) != 0) {
		return RES_ERROR;
	}
	return RES_OK;
}

DRESULT disk_ioctl(BYTE pdrv, BYTE cmd, void *buff)
{
	(void)pdrv;
	switch (cmd) {
	case CTRL_SYNC:
		return RES_OK;
	case GET_SECTOR_COUNT:
		*(LBA_t *)buff = flash_fat_sector_count();
		return RES_OK;
	case GET_SECTOR_SIZE:
		*(WORD *)buff = 512;
		return RES_OK;
	case GET_BLOCK_SIZE:
		*(DWORD *)buff = 4096 / 512; // erase unit in sectors
		return RES_OK;
	default:
		return RES_PARERR;
	}
}
