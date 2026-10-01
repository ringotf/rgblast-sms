#pragma once

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

// Bytes before FatFS LBA 0 (firmware + spare). See layout comment in flash_fat.c.
uint32_t flash_fat_firmware_reserve(void);

// Runtime flash size via JEDEC RDID (0x9F), capped at PICO_FLASH_SIZE_BYTES.
uint32_t flash_fat_detect_size(void);

// Absolute flash offset of LBA 0 (erase-aligned, == firmware reserve).
uint32_t flash_fat_base_offset(void);

// Number of 512-byte sectors in the FatFS region.
uint32_t flash_fat_sector_count(void);

// diskio glue (pdrv ignored; single volume).
int flash_fat_disk_init(void);
int flash_fat_disk_status(void);
int flash_fat_read(uint32_t lba, uint8_t *buf, uint32_t count);
int flash_fat_write(uint32_t lba, const uint8_t *buf, uint32_t count);

// Mount FatFS. writable=false -> disk reports write-protect.
bool flash_fat_mount(bool writable);
void flash_fat_unmount(void);

// Mount or f_mkfs when missing/mismatched BPB (capacity growth forces reformat).
bool flash_fat_ensure_formatted(void);

// RO / RW gate used by disk_write.
void flash_fat_set_writable(bool writable);
bool flash_fat_is_writable(void);

// When true, FatFS writes use IRQ-masked flash_range_* (DVI-paused persist
// or screenshot while core1 encode still runs without flash_safe_execute).
void flash_fat_set_direct_program(bool direct);
bool flash_fat_is_mounted(void);

/* Optional keep-alive between flash erase/program units while IRQs are on.
 * Screenshot registers dvi_poll_dim_encode pumps so TMDS does not starve for
 * the whole multi-sector dump. NULL = no callback. */
typedef void (*flash_fat_keepalive_fn)(void);
void flash_fat_set_keepalive(flash_fat_keepalive_fn fn);

#ifdef __cplusplus
}
#endif
