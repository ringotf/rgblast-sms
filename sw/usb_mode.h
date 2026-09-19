#pragma once

#include <stdbool.h>

// Set before tusb_init: MSC storage vs normal CDC+Reset / HDMI path.
extern bool g_usb_msc_mode;

// Call after PAUSE GPIO is input+pulled: held (active-low) → MSC mode.
void usb_msc_boot_prepare(bool pause_held);
