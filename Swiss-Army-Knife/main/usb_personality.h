// USB "personalities". The pager enumerates as exactly one of these, chosen in the
// mode menu. USB stays detached (only the ROM USB-Serial/JTAG port is present, which
// keeps flashing easy) until a personality is started.
#pragma once

#include <stdbool.h>
#include "esp_err.h"

typedef enum {
    USB_PERSONALITY_NCM,       // CDC-NCM USB Ethernet adapter
    USB_PERSONALITY_BTH,       // USB Bluetooth HCI controller (class E0/01/01)
    USB_PERSONALITY_HID_KBD,   // Boot-protocol HID keyboard
    USB_PERSONALITY_NCM_ROUTER,  // CDC-NCM USB Ethernet, the pager routes it (NAT) to Wi-Fi
    USB_PERSONALITY_CDC_SNIFFER, // CDC-ACM capture stream + read-only drive with the bridge apps
} usb_personality_t;

esp_err_t usb_personality_start(usb_personality_t p);
bool usb_personality_mounted(void);
