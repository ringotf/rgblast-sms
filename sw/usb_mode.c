#include "usb_mode.h"

bool g_usb_msc_mode = false;

void usb_msc_boot_prepare(bool pause_held)
{
	// Default is HDMI. Storage only when pause is held at power-up so a
	// USB power/data cable cannot trap the board in MSC with no DVI.
	g_usb_msc_mode = pause_held;
}
