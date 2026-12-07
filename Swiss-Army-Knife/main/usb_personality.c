#include "usb_personality.h"

#include <stdio.h>
#include "esp_check.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "class/msc/msc.h"
#include "tinyusb.h"
#include "tinyusb_default_config.h"
#include "tusb.h"
#include "usb_hid_report.h"

static const char *TAG = "usb";

// Espressif VID with PIDs from the range Espressif leaves for TinyUSB-based devices.
// Each personality gets its own PID so host OSes never reuse a cached driver binding
// from a different mode.
#define USB_VID          0x303A
#define USB_PID_NCM      0x4D01
#define USB_PID_BTH      0x4D02
#define USB_PID_HID      0x4D03
#define USB_PID_ROUTER   0x4D05
// Kismet Sniffer: the same ID and protocol as the AtomS3-Lite-Dongle's sniffer mode, so
// its bridges (AtomS3 Sniffer.app, atoms3-sniff.py, atoms3-sniff.ps1) find the pager too.
#define USB_PID_SNIFFER  0x4D13

// String descriptor indices. NCM's MAC string must sit at the index esp_tinyusb
// fills in (STRID_MAC = 6 with CDC + NCM enabled, MSC/MTP disabled).
enum { STR_LANG, STR_MANUF, STR_PRODUCT, STR_SERIAL, STR_ITF, STR_ITF2, STR_MAC, STR_COUNT };
extern uint8_t tusb_get_mac_string_id(void);

static char s_serial[13];
static const char *s_strings[STR_COUNT] = {
    [STR_LANG] = (const char[]){ 0x09, 0x04 },
    [STR_MANUF] = "LilyGo Pager",
    [STR_SERIAL] = s_serial,
    [STR_ITF2] = "",
    [STR_MAC] = "",
};

// --- CDC-NCM network adapter ------------------------------------------------
static const tusb_desc_device_t s_dev_ncm = {
    .bLength = sizeof(tusb_desc_device_t),
    .bDescriptorType = TUSB_DESC_DEVICE,
    .bcdUSB = 0x0200,
    .bDeviceClass = TUSB_CLASS_MISC,          // IAD present
    .bDeviceSubClass = MISC_SUBCLASS_COMMON,
    .bDeviceProtocol = MISC_PROTOCOL_IAD,
    .bMaxPacketSize0 = CFG_TUD_ENDPOINT0_SIZE,
    .idVendor = USB_VID,
    .idProduct = USB_PID_NCM,
    .bcdDevice = 0x0100,
    .iManufacturer = STR_MANUF,
    .iProduct = STR_PRODUCT,
    .iSerialNumber = STR_SERIAL,
    .bNumConfigurations = 1,
};
static const uint8_t s_cfg_ncm[] = {
    TUD_CONFIG_DESCRIPTOR(1, 2, 0, TUD_CONFIG_DESC_LEN + TUD_CDC_NCM_DESC_LEN, 0, 250),
    TUD_CDC_NCM_DESCRIPTOR(0, STR_ITF, STR_MAC, 0x81, 64, 0x02, 0x82, 64, CFG_TUD_NET_MTU),
};

// Wi-Fi Router: same NCM adapter, own PID so hosts keep its settings apart from the bridge.
static tusb_desc_device_t s_dev_ncm_router;

// --- Kismet Sniffer: CDC-ACM serial port (capture stream) + read-only USB drive with the
// bridge apps (msc_drive.c). Layout identical to the AtomS3 sniffer (bcdDevice 2.00).
static const tusb_desc_device_t s_dev_sniffer = {
    .bLength = sizeof(tusb_desc_device_t),
    .bDescriptorType = TUSB_DESC_DEVICE,
    .bcdUSB = 0x0200,
    .bDeviceClass = TUSB_CLASS_MISC,          // IAD present
    .bDeviceSubClass = MISC_SUBCLASS_COMMON,
    .bDeviceProtocol = MISC_PROTOCOL_IAD,
    .bMaxPacketSize0 = CFG_TUD_ENDPOINT0_SIZE,
    .idVendor = USB_VID,
    .idProduct = USB_PID_SNIFFER,
    .bcdDevice = 0x0200,
    .iManufacturer = STR_MANUF,
    .iProduct = STR_PRODUCT,
    .iSerialNumber = STR_SERIAL,
    .bNumConfigurations = 1,
};
static const uint8_t s_cfg_sniffer[] = {
    TUD_CONFIG_DESCRIPTOR(1, 3, 0, TUD_CONFIG_DESC_LEN + TUD_CDC_DESC_LEN + TUD_MSC_DESC_LEN, 0, 250),
    TUD_CDC_DESCRIPTOR(0, STR_ITF, 0x81, 8, 0x02, 0x82, 64),
    TUD_MSC_DESCRIPTOR(2, STR_ITF2, 0x03, 0x83, 64),
};
_Static_assert(sizeof(s_cfg_sniffer) == TUD_CONFIG_DESC_LEN + TUD_CDC_DESC_LEN + TUD_MSC_DESC_LEN, "sniffer descriptor length");

// --- Bluetooth HCI controller -----------------------------------------------
// Device class E0/01/01 so Linux btusb and the Windows generic Bluetooth radio
// driver bind without any vendor driver. Interface 1 is the (unused) SCO/ISO
// interface with zero-bandwidth endpoints, as on real dongles.
static const tusb_desc_device_t s_dev_bth = {
    .bLength = sizeof(tusb_desc_device_t),
    .bDescriptorType = TUSB_DESC_DEVICE,
    .bcdUSB = 0x0200,
    .bDeviceClass = TUD_BT_APP_CLASS,
    .bDeviceSubClass = TUD_BT_APP_SUBCLASS,
    .bDeviceProtocol = TUD_BT_PROTOCOL_PRIMARY_CONTROLLER,
    .bMaxPacketSize0 = CFG_TUD_ENDPOINT0_SIZE,
    .idVendor = USB_VID,
    .idProduct = USB_PID_BTH,
    .bcdDevice = 0x0100,
    .iManufacturer = STR_MANUF,
    .iProduct = STR_PRODUCT,
    .iSerialNumber = STR_SERIAL,
    .bNumConfigurations = 1,
};
#define BTH_PRI_LEN (9 + 7 + 7 + 7)
#define BTH_ISO_LEN (9 + 7 + 7)
_Static_assert(CFG_TUD_BTH_ISO_ALT_COUNT == 1, "BTH descriptor below assumes one ISO alt setting");
static const uint8_t s_cfg_bth[] = {
    TUD_CONFIG_DESCRIPTOR(1, 2, 0, TUD_CONFIG_DESC_LEN + BTH_PRI_LEN + BTH_ISO_LEN, 0, 250),
    TUD_BTH_PRI_ITF(0, STR_ITF, 0x81, CFG_TUD_BTH_EVENT_EPSIZE, 1, 0x82, 0x02, CFG_TUD_BTH_DATA_EPSIZE)
    TUD_BTH_ISO_ITFS(1, 0x83, 0x03, 0),
};

// --- HID keyboard -----------------------------------------------------------
static const tusb_desc_device_t s_dev_hid = {
    .bLength = sizeof(tusb_desc_device_t),
    .bDescriptorType = TUSB_DESC_DEVICE,
    .bcdUSB = 0x0200,
    .bDeviceClass = 0,
    .bDeviceSubClass = 0,
    .bDeviceProtocol = 0,
    .bMaxPacketSize0 = CFG_TUD_ENDPOINT0_SIZE,
    .idVendor = USB_VID,
    .idProduct = USB_PID_HID,
    .bcdDevice = 0x0100,
    .iManufacturer = STR_MANUF,
    .iProduct = STR_PRODUCT,
    .iSerialNumber = STR_SERIAL,
    .bNumConfigurations = 1,
};
// Boot-protocol keyboard (subclass 1 / protocol 1) so it also works in BIOS/UEFI setup.
static const uint8_t s_cfg_hid[] = {
    TUD_CONFIG_DESCRIPTOR(1, 1, 0, TUD_CONFIG_DESC_LEN + TUD_HID_DESC_LEN,
                          TUSB_DESC_CONFIG_ATT_REMOTE_WAKEUP, 100),
    TUD_HID_DESCRIPTOR(0, STR_ITF, HID_ITF_PROTOCOL_KEYBOARD, sizeof(g_hid_keyboard_report_desc), 0x81, 8, 10),
};

_Static_assert(sizeof(s_cfg_ncm) == TUD_CONFIG_DESC_LEN + TUD_CDC_NCM_DESC_LEN, "NCM descriptor length");
_Static_assert(sizeof(s_cfg_bth) == TUD_CONFIG_DESC_LEN + BTH_PRI_LEN + BTH_ISO_LEN, "BTH descriptor length");
_Static_assert(sizeof(s_cfg_hid) == TUD_CONFIG_DESC_LEN + TUD_HID_DESC_LEN, "HID descriptor length");

esp_err_t usb_personality_start(usb_personality_t p)
{
    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_BASE);
    snprintf(s_serial, sizeof(s_serial), "%02X%02X%02X%02X%02X%02X", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

    if (tusb_get_mac_string_id() != STR_MAC) {
        ESP_LOGE(TAG, "NCM MAC string index mismatch (%u != %u)", tusb_get_mac_string_id(), STR_MAC);
        return ESP_ERR_INVALID_STATE;
    }

    tinyusb_config_t cfg = TINYUSB_DEFAULT_CONFIG();
    cfg.descriptor.string = s_strings;
    cfg.descriptor.string_count = STR_COUNT;

    switch (p) {
    case USB_PERSONALITY_NCM:
        s_strings[STR_PRODUCT] = "Pager USB Wi-Fi Adapter";
        s_strings[STR_ITF] = "Pager Wi-Fi Ethernet";
        cfg.descriptor.device = &s_dev_ncm;
        cfg.descriptor.full_speed_config = s_cfg_ncm;
        break;
    case USB_PERSONALITY_NCM_ROUTER:
        s_strings[STR_PRODUCT] = "Pager USB Router";
        s_strings[STR_ITF] = "Pager Router Ethernet";
        s_dev_ncm_router = s_dev_ncm;
        s_dev_ncm_router.idProduct = USB_PID_ROUTER;
        cfg.descriptor.device = &s_dev_ncm_router;
        cfg.descriptor.full_speed_config = s_cfg_ncm;
        break;
    case USB_PERSONALITY_CDC_SNIFFER:
        s_strings[STR_PRODUCT] = "Pager Wi-Fi BLE Sniffer";
        s_strings[STR_ITF] = "Sniffer stream";
        s_strings[STR_ITF2] = "Bridge apps";
        cfg.descriptor.device = &s_dev_sniffer;
        cfg.descriptor.full_speed_config = s_cfg_sniffer;
        break;
    case USB_PERSONALITY_BTH:
        s_strings[STR_PRODUCT] = "Pager Bluetooth LE Adapter";
        s_strings[STR_ITF] = "Bluetooth HCI";
        cfg.descriptor.device = &s_dev_bth;
        cfg.descriptor.full_speed_config = s_cfg_bth;
        break;
    case USB_PERSONALITY_HID_KBD:
        s_strings[STR_PRODUCT] = "Pager Keyboard";
        s_strings[STR_ITF] = "Keyboard";
        cfg.descriptor.device = &s_dev_hid;
        cfg.descriptor.full_speed_config = s_cfg_hid;
        break;
    default:
        return ESP_ERR_INVALID_ARG;
    }
    ESP_RETURN_ON_ERROR(tinyusb_driver_install(&cfg), TAG, "tinyusb install");
    ESP_LOGI(TAG, "USB personality %d started", p);
    return ESP_OK;
}

// The pager runs on its battery and doesn't watch VBUS, so the USB stack never hears about
// an unplug and tud_mounted() stays true. An unplugged (or sleeping) host leaves the bus
// idle, which the controller reports as "suspended": count that as not connected.
bool usb_personality_mounted(void)
{
    return tud_mounted() && !tud_suspended();
}
