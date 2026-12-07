// USB "personalities". The AtomS3 enumerates as exactly one of these, chosen by the
// button at boot.
#pragma once

#include <stdbool.h>
#include "esp_err.h"

typedef enum {
    USB_PERSONALITY_NCM,       // CDC-NCM USB Ethernet adapter
    USB_PERSONALITY_BTH,       // USB Bluetooth HCI controller (class E0/01/01)
    USB_PERSONALITY_CDC_SNIFFER, // CDC-ACM serial port streaming captured frames
    USB_PERSONALITY_NCM_HUNTER,  // CDC-NCM USB Ethernet with the hunter web app behind it
} usb_personality_t;

esp_err_t usb_personality_start(usb_personality_t p);
bool usb_personality_mounted(void);

// NCM link state ("cable plugged in") as the computer sees it. May be called before
// usb_personality_start() to set the state reported at enumeration.
void usb_personality_set_net_link(bool up);
