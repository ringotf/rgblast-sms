#pragma once

#include <stdbool.h>
#include <stdint.h>

// Set before tusb_init: MSC storage vs normal CDC+Reset / HDMI path.
// The descriptor callback reads this live, so it can still change until
// the host sends SETUP.
extern bool g_usb_msc_mode;

void usb_msc_boot_prepare(bool enable_storage);

// After tusb_init: true if the host sends SETUP within timeout_ms.
bool usb_msc_host_present(uint32_t timeout_ms);
