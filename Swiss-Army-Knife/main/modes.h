#pragma once

#include <stdbool.h>

typedef enum {
    MODE_WIFI_ADAPTER = 0,
    MODE_BLE_ADAPTER,
    MODE_USB_KEYBOARD,
    MODE_WIFI_ROUTER,
    MODE_SNIFFER,
    MODE_COUNT
} app_mode_t;

// Each mode takes over the device and never returns. Leaving a mode reboots back
// to the mode menu (USB descriptors and radio stacks can't be cleanly swapped live).
void mode_wifi_adapter_run(void);
void mode_ble_adapter_run(void);
void mode_usb_keyboard_run(void);
void mode_wifi_router_run(void);
void mode_sniffer_run(void);

// Asks "Leave <name>?" and reboots to the mode menu if confirmed. Returns if not.
void mode_leave_prompt(const char *name);
