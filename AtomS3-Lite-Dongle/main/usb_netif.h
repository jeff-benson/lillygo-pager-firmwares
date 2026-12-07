// An lwIP network interface on the USB NCM link, so the AtomS3 itself has an IP address
// that the computer/phone on the other end of the cable can talk to.
//
// The AtomS3 is 192.168.7.1 and runs a DHCP server that hands the host 192.168.7.x.
// The lease offers no router and no DNS server, so the host keeps using its own
// internet connection (cellular / Wi-Fi) and only 192.168.7.0/24 goes over USB.
#pragma once

#include "esp_err.h"

#define USB_NETIF_IP_STR "192.168.7.1"

// Starts the USB NCM personality `personality` (a usb_personality_t) and the network
// interface on it. Call esp_netif_init() and esp_event_loop_create_default() first.
esp_err_t usb_netif_start(int personality);
