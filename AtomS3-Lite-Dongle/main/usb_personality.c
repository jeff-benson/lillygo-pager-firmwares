#include "usb_personality.h"

#include <stdio.h>
#include "esp_check.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "device/usbd_pvt.h"
#include "class/msc/msc.h"
#include "tinyusb.h"
#include "tinyusb_default_config.h"
#include "tusb.h"

static const char *TAG = "usb";

// Espressif VID with PIDs from the range Espressif leaves for TinyUSB-based devices.
// Each personality gets its own PID so host OSes never reuse a cached driver binding
// from a different mode.
#define USB_VID          0x303A
#define USB_PID_NCM      0x4D11
#define USB_PID_BTH      0x4D12
#define USB_PID_SNIFFER  0x4D13   // tools/atoms3-sniff.py looks for this
#define USB_PID_HUNTER   0x4D14

// String descriptor indices. NCM's MAC string must sit at the index esp_tinyusb
// fills in (STRID_MAC = 6 with CDC + NCM enabled, MSC/MTP disabled).
enum { STR_LANG, STR_MANUF, STR_PRODUCT, STR_SERIAL, STR_ITF, STR_SPARE, STR_MAC, STR_COUNT };
extern uint8_t tusb_get_mac_string_id(void);

static char s_serial[13];
static const char *s_strings[STR_COUNT] = {
    [STR_LANG] = (const char[]){ 0x09, 0x04 },
    [STR_MANUF] = "M5Stack AtomS3 Lite",
    [STR_SERIAL] = s_serial,
    [STR_SPARE] = "",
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
// Hunter mode: same NCM adapter, own PID so hosts don't reuse the bridge's settings.
static tusb_desc_device_t s_dev_ncm_hunter;
static const uint8_t s_cfg_ncm[] = {
    TUD_CONFIG_DESCRIPTOR(1, 2, 0, TUD_CONFIG_DESC_LEN + TUD_CDC_NCM_DESC_LEN, 0, 250),
    TUD_CDC_NCM_DESCRIPTOR(0, STR_ITF, STR_MAC, 0x81, 64, 0x02, 0x82, 64, CFG_TUD_NET_MTU),
};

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

// --- Sniffer: CDC-ACM serial port (the capture stream) plus a small read-only USB
// drive "ATOMS3" carrying the bridge app/scripts for macOS, Linux and Windows
// (msc_drive.c). Both are driverless everywhere. bcdDevice 2.00: the interface layout
// changed from the serial-only 1.00, and Windows caches descriptors per VID/PID/bcdDevice.
static const tusb_desc_device_t s_dev_cdc = {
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
static const uint8_t s_cfg_cdc[] = {
    TUD_CONFIG_DESCRIPTOR(1, 3, 0, TUD_CONFIG_DESC_LEN + TUD_CDC_DESC_LEN + TUD_MSC_DESC_LEN, 0, 250),
    TUD_CDC_DESCRIPTOR(0, STR_ITF, 0x81, 8, 0x02, 0x82, 64),
    TUD_MSC_DESCRIPTOR(2, STR_SPARE, 0x03, 0x83, 64),
};

_Static_assert(sizeof(s_cfg_cdc) == TUD_CONFIG_DESC_LEN + TUD_CDC_DESC_LEN + TUD_MSC_DESC_LEN, "CDC descriptor length");
_Static_assert(sizeof(s_cfg_ncm) == TUD_CONFIG_DESC_LEN + TUD_CDC_NCM_DESC_LEN, "NCM descriptor length");
_Static_assert(sizeof(s_cfg_bth) == TUD_CONFIG_DESC_LEN + BTH_PRI_LEN + BTH_ISO_LEN, "BTH descriptor length");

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
        s_strings[STR_PRODUCT] = "AtomS3 USB Wi-Fi Adapter";
        s_strings[STR_ITF] = "AtomS3 Wi-Fi Ethernet";
        cfg.descriptor.device = &s_dev_ncm;
        cfg.descriptor.full_speed_config = s_cfg_ncm;
        break;
    case USB_PERSONALITY_NCM_HUNTER:
        s_strings[STR_PRODUCT] = "AtomS3 Hunter";
        s_strings[STR_ITF] = "AtomS3 Hunter Ethernet";
        s_dev_ncm_hunter = s_dev_ncm;
        s_dev_ncm_hunter.idProduct = USB_PID_HUNTER;
        cfg.descriptor.device = &s_dev_ncm_hunter;
        cfg.descriptor.full_speed_config = s_cfg_ncm;
        break;
    case USB_PERSONALITY_BTH:
        s_strings[STR_PRODUCT] = "AtomS3 Bluetooth LE Adapter";
        s_strings[STR_ITF] = "Bluetooth HCI";
        cfg.descriptor.device = &s_dev_bth;
        cfg.descriptor.full_speed_config = s_cfg_bth;
        break;
    case USB_PERSONALITY_CDC_SNIFFER:
        s_strings[STR_PRODUCT] = "AtomS3 Wi-Fi BLE Sniffer";
        s_strings[STR_ITF] = "Sniffer stream";
        s_strings[STR_SPARE] = "AtomS3 bridge apps";
        cfg.descriptor.device = &s_dev_cdc;
        cfg.descriptor.full_speed_config = s_cfg_cdc;
        break;
    default:
        return ESP_ERR_INVALID_ARG;
    }
    ESP_RETURN_ON_ERROR(tinyusb_driver_install(&cfg), TAG, "tinyusb install");
    ESP_LOGI(TAG, "USB personality %d started", p);
    return ESP_OK;
}

bool usb_personality_mounted(void)
{
    return tud_mounted();
}

// --- NCM link state -----------------------------------------------------------
static volatile bool s_net_link_up;

// Read by TinyUSB when the host configures the NCM interface.
bool tud_network_default_link_state_cb(void)
{
    return s_net_link_up;
}

static void link_state_fn(void *arg)
{
    tud_network_link_state(0, arg != NULL);
}

void usb_personality_set_net_link(bool up)
{
    s_net_link_up = up;
    if (tud_inited()) {
        usbd_defer_func(link_state_fn, up ? (void *)1 : NULL, false);
    }
}
