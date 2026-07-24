/*
 * USB descriptors: CDC (stdio + FB dump) + RPi USB reset vendor interface
 * so picotool can reboot into BOOTSEL from a running app.
 *
 * Layout matches pico_stdio_usb defaults:
 *   ITF 0/1 = CDC, ITF 2 = Reset (hardcoded in reset_interface.c MS OS desc)
 */
#include <string.h>
#include "tusb.h"
#include "pico/unique_id.h"
#include "pico/usb_reset_interface.h"

#ifndef USBD_VID
#define USBD_VID 0x2E8A // Raspberry Pi — required for picotool discovery
#endif
// picotool only auto-detects known RPi PIDs as “stdio with reset”.
// Custom PIDs (0xA56x) need:  picotool reboot -f -u --pid 0xA566
// Use the stock SDK CDC PID so -f works without flags.
#ifndef USBD_PID
#define USBD_PID 0x000a // Pico SDK CDC (RP2040) — PRODUCT_ID_RP2040_STDIO_USB
#endif

enum {
	STRID_LANGID = 0,
	STRID_MANUFACTURER,
	STRID_PRODUCT,
	STRID_SERIAL,
	STRID_CDC,
	STRID_RPI_RESET,
};

enum {
	ITF_NUM_CDC = 0,
	ITF_NUM_CDC_DATA,
	ITF_NUM_RPI_RESET, // must stay 2 — MS OS 2.0 subset in reset_interface.c
	ITF_NUM_TOTAL
};

#define EPNUM_CDC_NOTIF  0x81
#define EPNUM_CDC_OUT    0x02
#define EPNUM_CDC_IN     0x82

// Vendor interface, 0 endpoints (control only) — same as pico_stdio_usb
#define TUD_RPI_RESET_DESC_LEN  9
#define TUD_RPI_RESET_DESCRIPTOR(_itfnum, _stridx) \
	9, TUSB_DESC_INTERFACE, _itfnum, 0, 0, \
	TUSB_CLASS_VENDOR_SPECIFIC, RESET_INTERFACE_SUBCLASS, RESET_INTERFACE_PROTOCOL, _stridx

#define CONFIG_TOTAL_LEN  (TUD_CONFIG_DESC_LEN + TUD_CDC_DESC_LEN + TUD_RPI_RESET_DESC_LEN)

static tusb_desc_device_t const desc_device = {
	.bLength            = sizeof(tusb_desc_device_t),
	.bDescriptorType    = TUSB_DESC_DEVICE,
	// 2.10 + MS OS 2.0 BOS (provided by pico_stdio_usb reset_interface.c) for
	// driverless WinUSB on the reset interface (picotool on Windows).
	.bcdUSB             = 0x0210,
	.bDeviceClass       = TUSB_CLASS_MISC,
	.bDeviceSubClass    = MISC_SUBCLASS_COMMON,
	.bDeviceProtocol    = MISC_PROTOCOL_IAD,
	.bMaxPacketSize0    = CFG_TUD_ENDPOINT0_SIZE,
	.idVendor           = USBD_VID,
	.idProduct          = USBD_PID,
	.bcdDevice          = 0x0112,
	.iManufacturer      = STRID_MANUFACTURER,
	.iProduct           = STRID_PRODUCT,
	.iSerialNumber      = STRID_SERIAL,
	.bNumConfigurations = 1,
};

uint8_t const *tud_descriptor_device_cb(void)
{
	return (uint8_t const *)&desc_device;
}

static uint8_t const desc_configuration[] = {
	TUD_CONFIG_DESCRIPTOR(1, ITF_NUM_TOTAL, 0, CONFIG_TOTAL_LEN, 0x00, 250),
	TUD_CDC_DESCRIPTOR(ITF_NUM_CDC, STRID_CDC, EPNUM_CDC_NOTIF, 8,
		EPNUM_CDC_OUT, EPNUM_CDC_IN, 64),
	TUD_RPI_RESET_DESCRIPTOR(ITF_NUM_RPI_RESET, STRID_RPI_RESET),
};

_Static_assert(sizeof(desc_configuration) == CONFIG_TOTAL_LEN,
	"USB config descriptor length mismatch");
_Static_assert(ITF_NUM_RPI_RESET == 2,
	"Reset interface must be #2 for pico_stdio_usb MS OS 2.0 descriptor");

uint8_t const *tud_descriptor_configuration_cb(uint8_t index)
{
	(void)index;
	return desc_configuration;
}

static char usbd_serial_str[PICO_UNIQUE_BOARD_ID_SIZE_BYTES * 2 + 1];

static char const *string_desc_arr[] = {
	[STRID_LANGID]       = (const char[]){ 0x09, 0x04 },
	[STRID_MANUFACTURER] = "RGBlast",
	[STRID_PRODUCT]      = "RGBlast SMS",
	[STRID_SERIAL]       = usbd_serial_str,
	[STRID_CDC]          = "RGBlast CDC",
	[STRID_RPI_RESET]    = "Reset",
};

static uint16_t _desc_str[32];

uint16_t const *tud_descriptor_string_cb(uint8_t index, uint16_t langid)
{
	(void)langid;
	uint8_t chr_count;

	if (!usbd_serial_str[0]) {
		pico_get_unique_board_id_string(usbd_serial_str, sizeof(usbd_serial_str));
	}

	if (index == 0) {
		memcpy(&_desc_str[1], string_desc_arr[0], 2);
		chr_count = 1;
	} else {
		if (index >= sizeof(string_desc_arr) / sizeof(string_desc_arr[0])) {
			return NULL;
		}
		const char *str = string_desc_arr[index];
		if (!str) {
			return NULL;
		}
		chr_count = (uint8_t)strlen(str);
		if (chr_count > 31) {
			chr_count = 31;
		}
		for (uint8_t i = 0; i < chr_count; i++) {
			_desc_str[1 + i] = str[i];
		}
	}

	_desc_str[0] = (uint16_t)((TUSB_DESC_STRING << 8) | (2 * chr_count + 2));
	return _desc_str;
}
