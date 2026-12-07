#pragma once

#include <stdint.h>
#include "tusb.h"

// Standard boot-compatible keyboard report (no report ID): modifiers, reserved, 6 keycodes,
// plus a 5-bit LED output report.
static const uint8_t g_hid_keyboard_report_desc[] = {
    TUD_HID_REPORT_DESC_KEYBOARD()
};
