#include "usb_mode.h"

#include "pico/stdlib.h"
#include "tusb.h"

bool g_usb_msc_mode = false;

void usb_msc_boot_prepare(bool enable_storage)
{
	g_usb_msc_mode = enable_storage;
}

bool usb_msc_host_present(uint32_t timeout_ms)
{
	uint32_t start = time_us_32();
	uint32_t budget_us = timeout_ms * 1000u;

	do {
		tud_task();
		if (tud_connected()) {
			return true;
		}
		sleep_ms(10);
	} while ((uint32_t)(time_us_32() - start) < budget_us);

	tud_task();
	return tud_connected();
}
