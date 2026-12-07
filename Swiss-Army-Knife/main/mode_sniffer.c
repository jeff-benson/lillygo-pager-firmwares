// Mode 5: Kismet Sniffer. Wi-Fi + BLE capture streamed over USB serial.
//
// A port of the AtomS3-Lite-Dongle's sniffer mode with the same USB ID (303A:4D13) and
// the same protocol, so the same bridges work: AtomS3 Sniffer.app, atoms3-sniff.py
// (macOS/Linux) and atoms3-sniff.ps1 (Windows). They are on the read-only "PAGER" USB
// drive the pager shows in this mode (msc_drive.c, image built by tools/make-drive.py).
//
// Records are already in pcap link-layer formats; the bridge only adds pcap headers:
//   Wi-Fi  LINKTYPE_IEEE802_11_RADIOTAP (127): radiotap (flags, channel, dBm) + 802.11 frame
//   BLE    LINKTYPE_BLUETOOTH_LE_LL_WITH_PHDR (256): BTLE RF header + link-layer advertising
//          PDU rebuilt from the controller's advertising reports, with a valid CRC.
//
// Record framing (little endian):
//   0xA5 0x5A  type(u8)  reserved(u8)  len(u16)  orig_len(u16)  payload[len]
//   type 1 = Wi-Fi radiotap, 2 = BLE PHDR, 3 = status JSON text
// Host -> device commands (text lines): "hop", "chan <1-13>", "wifi on|off", "ble on|off"
//
// On the pager: turn the dial to lock a channel, press it to hop again, W / B toggle
// Wi-Fi / BLE capture, hold the dial to leave.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "board.h"
#include "display.h"
#include "esp_bt.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_wifi.h"
#include "freertos/ringbuf.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "keymap.h"
#include "modes.h"
#include "tinyusb.h"
#include "tinyusb_cdc_acm.h"
#include "tusb.h"
#include "ui.h"
#include "usb_personality.h"

static const char *TAG = "sniffer";

#define REC_WIFI   1
#define REC_BLE    2
#define REC_STATUS 3

#define SNAP_MGMT  512
#define SNAP_DATA  128
#define RB_SIZE    (64 * 1024)

typedef struct __attribute__((packed)) {
    uint8_t magic[2];
    uint8_t type;
    uint8_t reserved;
    uint16_t len;
    uint16_t orig_len;
} rec_hdr_t;

static RingbufHandle_t s_rb;
static volatile bool s_host_open;
static volatile bool s_wifi_on = true, s_ble_on = true;
static volatile bool s_hop = true;
static volatile uint8_t s_channel = 1;
static volatile uint32_t s_n_wifi, s_n_ble, s_n_drop;

// Queues one record; drops it if the buffer is full (never blocks the radio tasks).
static void emit(uint8_t type, const void *a, uint16_t alen, const void *b, uint16_t blen, uint16_t orig_len)
{
    if (!s_host_open) {
        return;
    }
    size_t total = sizeof(rec_hdr_t) + alen + blen;
    void *slot = NULL;
    if (xRingbufferSendAcquire(s_rb, &slot, total, 0) != pdTRUE || !slot) {
        s_n_drop++;
        return;
    }
    rec_hdr_t h = { { 0xA5, 0x5A }, type, 0, (uint16_t)(alen + blen), orig_len };
    memcpy(slot, &h, sizeof(h));
    if (alen) {
        memcpy((uint8_t *)slot + sizeof(h), a, alen);
    }
    if (blen) {
        memcpy((uint8_t *)slot + sizeof(h) + alen, b, blen);
    }
    xRingbufferSendComplete(s_rb, slot);
}

// ---------------------------------------------------------------------------
// Wi-Fi promiscuous capture
// ---------------------------------------------------------------------------
typedef struct __attribute__((packed)) {
    uint8_t version;
    uint8_t pad;
    uint16_t len;
    uint32_t present;
    uint8_t flags;        // bit 1
    uint8_t pad2;         // align channel to 2 bytes
    uint16_t chan_freq;   // bit 3
    uint16_t chan_flags;
    int8_t dbm_signal;    // bit 5
} radiotap_t;

static void wifi_promisc_cb(void *buf, wifi_promiscuous_pkt_type_t type)
{
    if (!s_wifi_on || (type != WIFI_PKT_MGMT && type != WIFI_PKT_DATA)) {
        return;
    }
    const wifi_promiscuous_pkt_t *p = buf;
    int len = p->rx_ctrl.sig_len;
    if (len > 4) {
        len -= 4;   // sig_len includes the FCS; drop it
    }
    if (len < 10) {
        return;
    }
    int snap = (type == WIFI_PKT_MGMT) ? SNAP_MGMT : SNAP_DATA;
    int cap = len < snap ? len : snap;

    uint8_t ch = p->rx_ctrl.channel;
    radiotap_t rt = {
        .version = 0,
        .len = sizeof(radiotap_t),
        .present = (1u << 1) | (1u << 3) | (1u << 5),
        .flags = 0,
        .chan_freq = (uint16_t)(ch == 14 ? 2484 : 2407 + 5 * ch),
        .chan_flags = 0x0080,   // 2 GHz
        .dbm_signal = (int8_t)p->rx_ctrl.rssi,
    };
    s_n_wifi++;
    emit(REC_WIFI, &rt, sizeof(rt), p->payload, (uint16_t)cap, (uint16_t)(sizeof(rt) + len));
}

static void hop_task(void *arg)
{
    static const uint8_t order[] = { 1, 6, 11, 2, 7, 12, 3, 8, 13, 4, 9, 5, 10 };
    int i = 0;
    uint8_t current = 0;
    while (true) {
        uint8_t want = s_hop ? order[i++ % sizeof(order)] : s_channel;
        if (want != current) {
            esp_wifi_set_channel(want, WIFI_SECOND_CHAN_NONE);
            current = want;
            s_channel = want;
        }
        vTaskDelay(pdMS_TO_TICKS(250));
    }
}

static void wifi_start(void)
{
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    // Receive-only on channels 1-13.
    wifi_country_t country = { .cc = "01", .schan = 1, .nchan = 13, .policy = WIFI_COUNTRY_POLICY_MANUAL };
    esp_wifi_set_country(&country);
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_NULL));
    ESP_ERROR_CHECK(esp_wifi_start());
    wifi_promiscuous_filter_t filt = { .filter_mask = WIFI_PROMIS_FILTER_MASK_MGMT | WIFI_PROMIS_FILTER_MASK_DATA };
    esp_wifi_set_promiscuous_filter(&filt);
    esp_wifi_set_promiscuous_rx_cb(wifi_promisc_cb);
    ESP_ERROR_CHECK(esp_wifi_set_promiscuous(true));
    xTaskCreate(hop_task, "hop", 2560, NULL, 4, NULL);
}

// ---------------------------------------------------------------------------
// BLE passive scanning via raw HCI (controller only, no host stack)
// ---------------------------------------------------------------------------
static SemaphoreHandle_t s_hci_cmd_done;

// The spec's BLE CRC: reflected LFSR, advertising init 0x555555 (reflected 0xAAAAAA).
static uint32_t ble_crc24(const uint8_t *buf, size_t len)
{
    uint32_t lfsr = 0xAAAAAA;
    for (size_t i = 0; i < len; i++) {
        uint8_t byte = buf[i];
        for (int j = 0; j < 8; j++) {
            int in = (byte ^ (int)lfsr) & 1;
            lfsr >>= 1;
            byte >>= 1;
            if (in) {
                lfsr ^= 0xDA6000u;
            }
        }
    }
    return lfsr;
}

typedef struct __attribute__((packed)) {
    uint8_t rf_channel;
    int8_t signal;
    int8_t noise;
    uint8_t access_offenses;
    uint8_t ref_access_address[4];
    uint16_t flags;
} btle_phdr_t;

// HCI legacy advertising event type -> link-layer PDU type
static int adv_pdu_type(uint8_t evt_type)
{
    switch (evt_type) {
    case 0x00: return 0x0;   // ADV_IND
    case 0x01: return 0x1;   // ADV_DIRECT_IND
    case 0x02: return 0x6;   // ADV_SCAN_IND
    case 0x03: return 0x2;   // ADV_NONCONN_IND
    case 0x04: return 0x4;   // SCAN_RSP
    default: return -1;
    }
}

static void emit_adv(uint8_t evt_type, uint8_t addr_type, const uint8_t addr[6], const uint8_t *data, uint8_t dlen,
                     int8_t rssi)
{
    int pdu = adv_pdu_type(evt_type);
    if (pdu < 0 || dlen > 31) {
        return;
    }
    uint8_t ll[4 + 2 + 6 + 6 + 31 + 3];
    size_t n = 0;
    ll[n++] = 0xD6; ll[n++] = 0xBE; ll[n++] = 0x89; ll[n++] = 0x8E;   // advertising access address
    size_t hdr = n;
    ll[n++] = (uint8_t)(pdu | ((addr_type & 1) << 6));                 // TxAdd = random address
    ll[n++] = 0;                                                       // length, filled below
    memcpy(ll + n, addr, 6);                                           // AdvA (HCI order = air order)
    n += 6;
    if (pdu == 0x1) {
        memset(ll + n, 0, 6);                                          // TargetA isn't reported
        n += 6;
    } else {
        memcpy(ll + n, data, dlen);
        n += dlen;
    }
    ll[hdr + 1] = (uint8_t)(n - hdr - 2);
    uint32_t crc = ble_crc24(ll + hdr, n - hdr);
    ll[n++] = crc & 0xFF;
    ll[n++] = (crc >> 8) & 0xFF;
    ll[n++] = (crc >> 16) & 0xFF;

    btle_phdr_t ph = {
        .rf_channel = 0,          // the controller doesn't say which of 37/38/39 it heard
        .signal = rssi,
        .noise = 0,
        .access_offenses = 0,
        .ref_access_address = { 0xD6, 0xBE, 0x89, 0x8E },
        .flags = (1 << 0) | (1 << 1) | (1 << 5) | (1 << 10) | (1 << 11),   // dewhitened, signal, ref AA, CRC checked+valid
    };
    s_n_ble++;
    emit(REC_BLE, &ph, sizeof(ph), ll, (uint16_t)n, (uint16_t)(sizeof(ph) + n));
}

// LE Advertising Report: fields are arrays across the reports (Core Vol 4 Part E 7.7.65.2).
static void parse_adv_report(const uint8_t *p, int len)
{
    if (len < 1) {
        return;
    }
    int nrep = p[0];
    const uint8_t *types = p + 1;
    const uint8_t *addr_types = types + nrep;
    const uint8_t *addrs = addr_types + nrep;
    const uint8_t *lens = addrs + 6 * nrep;
    const uint8_t *data = lens + nrep;
    if (lens + nrep > p + len) {
        return;
    }
    int total = 0;
    for (int i = 0; i < nrep; i++) {
        total += lens[i];
    }
    const int8_t *rssis = (const int8_t *)(data + total);
    if ((const uint8_t *)rssis + nrep > p + len) {
        return;
    }
    for (int i = 0; i < nrep; i++) {
        if (s_ble_on) {
            emit_adv(types[i], addr_types[i], addrs + 6 * i, data, lens[i], rssis[i]);
        }
        data += lens[i];
    }
}

static int vhci_recv(uint8_t *data, uint16_t len)
{
    if (len < 3 || data[0] != 0x04) {   // events only
        return 0;
    }
    uint8_t evt = data[1];
    if (evt == 0x0E || evt == 0x0F) {   // Command Complete / Command Status
        xSemaphoreGive(s_hci_cmd_done);
    } else if (evt == 0x3E && len >= 4 && data[3] == 0x02) {   // LE Meta: Advertising Report
        parse_adv_report(data + 4, len - 4);
    }
    return 0;
}

static void vhci_ready(void) {}

static const esp_vhci_host_callback_t s_vhci_cb = {
    .notify_host_send_available = vhci_ready,
    .notify_host_recv = vhci_recv,
};

static void hci_cmd(uint16_t opcode, const uint8_t *params, uint8_t plen)
{
    uint8_t buf[4 + 32];
    buf[0] = 0x01;
    buf[1] = opcode & 0xFF;
    buf[2] = opcode >> 8;
    buf[3] = plen;
    memcpy(buf + 4, params, plen);
    for (int i = 0; i < 100 && !esp_vhci_host_check_send_available(); i++) {
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    xSemaphoreTake(s_hci_cmd_done, 0);
    esp_vhci_host_send_packet(buf, 4 + plen);
    if (xSemaphoreTake(s_hci_cmd_done, pdMS_TO_TICKS(1000)) != pdTRUE) {
        ESP_LOGW(TAG, "HCI command 0x%04x timed out", opcode);
    }
}

static void ble_start(void)
{
    s_hci_cmd_done = xSemaphoreCreateBinary();
    esp_bt_controller_config_t cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_bt_controller_init(&cfg));
    ESP_ERROR_CHECK(esp_bt_controller_enable(ESP_BT_MODE_BLE));
    ESP_ERROR_CHECK(esp_vhci_host_register_callback(&s_vhci_cb));

    hci_cmd(0x0C03, NULL, 0);                                                    // Reset
    const uint8_t evmask[8] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x3F }; // incl. LE Meta
    hci_cmd(0x0C01, evmask, sizeof(evmask));                                     // Set Event Mask
    const uint8_t le_mask[8] = { 0x1F, 0, 0, 0, 0, 0, 0, 0 };                    // incl. Advertising Report
    hci_cmd(0x2001, le_mask, sizeof(le_mask));                                   // LE Set Event Mask
    // Passive scan (never transmits): interval 100 ms, window 50 ms, leaving air time for Wi-Fi.
    const uint8_t scan_params[7] = { 0x00, 0xA0, 0x00, 0x50, 0x00, 0x00, 0x00 };
    hci_cmd(0x200B, scan_params, sizeof(scan_params));                           // LE Set Scan Parameters
    const uint8_t scan_en[2] = { 0x01, 0x00 };                                   // enable, no duplicate filter
    hci_cmd(0x200C, scan_en, sizeof(scan_en));                                   // LE Set Scan Enable
}

// ---------------------------------------------------------------------------
// USB serial
// ---------------------------------------------------------------------------
static void handle_command(char *line)
{
    int ch;
    if (strcmp(line, "hop") == 0) {
        s_hop = true;
    } else if (sscanf(line, "chan %d", &ch) == 1 && ch >= 1 && ch <= 13) {
        s_channel = (uint8_t)ch;
        s_hop = false;
    } else if (strcmp(line, "wifi on") == 0) {
        s_wifi_on = true;
    } else if (strcmp(line, "wifi off") == 0) {
        s_wifi_on = false;
    } else if (strcmp(line, "ble on") == 0) {
        s_ble_on = true;
    } else if (strcmp(line, "ble off") == 0) {
        s_ble_on = false;
    }
}

static void cdc_rx_cb(int itf, cdcacm_event_t *event)
{
    static char line[48];
    static size_t n;
    uint8_t buf[64];
    size_t got = 0;
    if (tinyusb_cdcacm_read(itf, buf, sizeof(buf), &got) != ESP_OK) {
        return;
    }
    for (size_t i = 0; i < got; i++) {
        char c = (char)buf[i];
        if (c == '\n' || c == '\r') {
            line[n] = 0;
            if (n) {
                handle_command(line);
            }
            n = 0;
        } else if (n + 1 < sizeof(line)) {
            line[n++] = c;
        }
    }
}

static void cdc_line_state_cb(int itf, cdcacm_event_t *event)
{
    bool open = event->line_state_changed_data.dtr;
    s_host_open = open;
    if (open) {
        // A new session starts with the defaults.
        s_hop = true;
        s_wifi_on = true;
        s_ble_on = true;
    }
}

// An unplugged cable never drops DTR (no VBUS sensing), so treat a suspended bus as closed:
// otherwise the writer would keep queueing into a dead port.
static bool host_open(void)
{
    if (s_host_open && !usb_personality_mounted()) {
        s_host_open = false;
    }
    return s_host_open;
}

static void cdc_write_all(const uint8_t *data, size_t len)
{
    while (len && host_open()) {
        size_t q = tinyusb_cdcacm_write_queue(TINYUSB_CDC_ACM_0, data, len);
        data += q;
        len -= q;
        if (len || q == 0) {
            tinyusb_cdcacm_write_flush(TINYUSB_CDC_ACM_0, pdMS_TO_TICKS(50));
        }
    }
}

static void writer_task(void *arg)
{
    TickType_t last_status = xTaskGetTickCount();
    while (true) {
        size_t size = 0;
        void *item = xRingbufferReceive(s_rb, &size, pdMS_TO_TICKS(20));
        if (item) {
            if (host_open()) {
                cdc_write_all(item, size);
            }
            vRingbufferReturnItem(s_rb, item);
        }
        if (xTaskGetTickCount() - last_status >= pdMS_TO_TICKS(1000)) {
            last_status = xTaskGetTickCount();
            if (host_open()) {
                char json[128];
                int n = snprintf(json, sizeof(json),
                                 "{\"ch\":%u,\"hop\":%s,\"wifi\":%lu,\"ble\":%lu,\"drop\":%lu}", s_channel,
                                 s_hop ? "true" : "false", (unsigned long)s_n_wifi, (unsigned long)s_n_ble,
                                 (unsigned long)s_n_drop);
                rec_hdr_t h = { { 0xA5, 0x5A }, REC_STATUS, 0, (uint16_t)n, (uint16_t)n };
                cdc_write_all((const uint8_t *)&h, sizeof(h));
                cdc_write_all((const uint8_t *)json, n);
            }
        }
        if (!item) {
            tinyusb_cdcacm_write_flush(TINYUSB_CDC_ACM_0, 0);
        }
    }
}

// ---------------------------------------------------------------------------
// Screen
// ---------------------------------------------------------------------------
static void line(int row, const char *label, const char *value, uint16_t color)
{
    int y = UI_BODY_Y + 4 + row * 26;
    display_fill(0, y, DISP_W, 20, COL_BLACK);
    display_text(14, y, label, COL_GREY, COL_BLACK, 2);
    display_text(14 + 9 * 16, y, value, color, COL_BLACK, 2);
}

static void draw(bool full)
{
    if (full) {
        ui_header("Kismet Sniffer", NULL);
        ui_body_clear();
        ui_footer("Turn: lock ch  Press: hop  W/B: Wi-Fi/BLE  Hold: leave");
    }
    char v[48];
    bool mounted = usb_personality_mounted();
    bool open = host_open();
    line(0, "Computer", !mounted ? "plug in USB-C" : open ? "bridge connected" : "start a bridge app",
         open ? COL_GREEN : COL_YELLOW);
    if (s_hop) {
        snprintf(v, sizeof(v), "hopping 1-13 (%u)", s_channel);
    } else {
        snprintf(v, sizeof(v), "locked on %u", s_channel);
    }
    line(1, "Channel", v, s_hop ? COL_WHITE : COL_ACCENT);
    snprintf(v, sizeof(v), "%s  %lu frames", s_wifi_on ? "on " : "off", (unsigned long)s_n_wifi);
    line(2, "Wi-Fi", v, s_wifi_on ? COL_WHITE : COL_GREY);
    snprintf(v, sizeof(v), "%s  %lu adverts", s_ble_on ? "on " : "off", (unsigned long)s_n_ble);
    line(3, "BLE", v, s_ble_on ? COL_WHITE : COL_GREY);
    snprintf(v, sizeof(v), "%lu", (unsigned long)s_n_drop);
    line(4, "Dropped", v, s_n_drop ? COL_YELLOW : COL_GREY);
    line(5, "Bridges", mounted ? "on the PAGER drive" : "-", COL_GREY);
}

void mode_sniffer_run(void)
{
    s_rb = xRingbufferCreate(RB_SIZE, RINGBUF_TYPE_NOSPLIT);

    ESP_ERROR_CHECK(usb_personality_start(USB_PERSONALITY_CDC_SNIFFER));
    tinyusb_config_cdcacm_t acm = {
        .cdc_port = TINYUSB_CDC_ACM_0,
        .callback_rx = cdc_rx_cb,
        .callback_line_state_changed = cdc_line_state_cb,
    };
    ESP_ERROR_CHECK(tinyusb_cdcacm_init(&acm));
    xTaskCreate(writer_task, "sniff_usb", 4096, NULL, 6, NULL);

    wifi_start();
    ble_start();
    ESP_LOGI(TAG, "sniffer running");

    draw(true);
    board_input_flush();
    while (true) {
        input_event_t ev;
        if (!board_input_get(&ev, pdMS_TO_TICKS(500))) {
            draw(false);
            continue;
        }
        if (ev.type == INPUT_BTN_LONG) {
            mode_leave_prompt("Kismet Sniffer");
            draw(true);
            continue;
        }
        if (ev.type == INPUT_ROT_CW || ev.type == INPUT_ROT_CCW) {
            int ch = s_channel + (ev.type == INPUT_ROT_CW ? 1 : -1);
            if (s_hop) {
                ch = s_channel;   // first turn locks on the channel being listened to
            }
            s_channel = (uint8_t)(ch < 1 ? 13 : ch > 13 ? 1 : ch);
            s_hop = false;
        } else if (ev.type == INPUT_BTN_CLICK || (ev.type == INPUT_KEY && ev.pressed && ev.key == KEY_ENTER)) {
            s_hop = true;
        } else if (ev.type == INPUT_KEY && ev.pressed) {
            char c = kb_base_char(ev.key);
            if (c == 'w') {
                s_wifi_on = !s_wifi_on;
            } else if (c == 'b') {
                s_ble_on = !s_ble_on;
            }
        }
        draw(false);
    }
}
