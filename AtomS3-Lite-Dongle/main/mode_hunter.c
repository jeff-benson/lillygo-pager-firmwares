// Hunter mode: a standalone Wi-Fi / BLE device finder with a web app, over USB.
//
// The AtomS3 enumerates as a USB Ethernet adapter (CDC-NCM; works on iPhone/iPad, Mac,
// Windows, Linux), gives the host an address by DHCP and serves a web app at
// http://192.168.7.1/. Nothing to install and no login.
//
// Radios (receive only, never transmits):
//   Wi-Fi  promiscuous mode, hopping over a chosen set of channels 1-13 (or locked to one)
//   BLE    passive advertising scan through raw HCI (no host stack)
// Every frame updates a table of devices (Wi-Fi APs, Wi-Fi clients, BLE devices) with
// signal strength, channel, names and BLE manufacturer/service info. The web app reads it
// with small JSON requests and does the filtering and display.
//
// One "target" device can be selected; its signal samples are kept individually for the
// hunt view, and the LED blinks faster the stronger the target is heard (Geiger style),
// so the hunt still works with the phone's screen locked.
//
// HTTP API (all JSON):
//   GET  /api/devices?age=<ms>            device table (only devices heard in the last <ms>)
//   GET  /api/target?mac=<hex12>&b=<0|1>&since=<seq>
//                                          selects the target and returns its new samples
//   POST /api/target/clear                 no target
//   POST /api/radio?mask=&dwell=&wifi=&ble= channel bitmask (bit n = channel n), dwell ms,
//                                          Wi-Fi / BLE scanning on (1) or off (0)
//   POST /api/clear                        empty the device table
//
// LED: dim orange idle; with a target, orange blinks faster as its signal gets stronger,
// dim red when the target hasn't been heard for 5 s.
// Button click: next mode (BLE adapter).

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "board.h"
#include "esp_bt.h"
#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "modes.h"
#include "usb_netif.h"
#include "usb_personality.h"

static const char *TAG = "hunter";

#define MAX_DEV         400
#define OBS_QUEUE_LEN   192
#define TARGET_SAMPLES  256      // power of two
#define ALL_CHANNELS    0x3FFE   // bits 1..13

enum { K_AP = 1, K_CLIENT = 2, K_BLE = 3 };

// Device flags (also sent to the web app)
#define F_PROBE      0x01   // name is an SSID this client probed for
#define F_PRIVACY    0x02   // AP: encrypted
#define F_HIDDEN     0x04   // AP: hidden SSID
#define F_BLE_RANDOM 0x08   // BLE: random address (static or private)
#define F_BLE_CONN   0x10   // BLE: connectable advertising

// What an observation carries besides MAC/RSSI
#define H_NAME  0x01
#define H_BSSID 0x02
#define H_MFG   0x04
#define H_SVC   0x08
#define H_BEACON 0x10   // beacon / probe response: flags describe the network

// One received frame/advertisement, produced by the radio callbacks.
typedef struct {
    uint8_t mac[6];        // display order (first byte = OUI / most significant)
    uint8_t kind;
    int8_t rssi;
    uint8_t ch;
    uint8_t flags;
    uint8_t have;
    uint8_t name_len;
    uint8_t bssid[6];
    uint16_t company;      // BLE manufacturer data company ID
    uint8_t msub;          // first byte after the company ID (Apple: message type)
    uint8_t sdb;           // first byte of 16-bit service data
    uint16_t svc;          // 16-bit service UUID (service data, else first listed)
    char name[32];
} obs_t;

typedef struct {
    uint8_t mac[6];
    uint8_t kind;          // 0 = free slot
    uint8_t ch;
    int8_t rssi;
    int8_t rssi_max;
    int16_t avg_x16;       // exponential moving average, dBm * 16
    uint8_t flags;
    uint8_t msub;
    uint8_t sdb;
    uint8_t has_bssid;
    uint16_t company;
    uint16_t svc;
    uint8_t bssid[6];
    uint32_t first_ms;
    uint32_t last_ms;
    uint32_t pkts;
    char name[33];
} hdev_t;

typedef struct {
    uint32_t ms;
    int8_t rssi;
} sample_t;

static hdev_t s_dev[MAX_DEV];
static SemaphoreHandle_t s_lock;          // s_dev, s_target*, s_samples
static QueueHandle_t s_obs_q;

static bool s_target_set;
static uint8_t s_target_mac[6];
static bool s_target_ble;
static uint32_t s_target_seq;              // number of samples recorded for this target
static sample_t s_samples[TARGET_SAMPLES];

static volatile uint16_t s_chan_mask = ALL_CHANNELS;
static volatile uint16_t s_dwell_ms = 250;
static volatile bool s_wifi_on = true, s_ble_on = true;
static volatile uint8_t s_cur_ch = 1;
static volatile uint32_t s_n_wifi, s_n_ble, s_n_drop;

static inline uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

static void post_obs(const obs_t *o)
{
    if (xQueueSend(s_obs_q, o, 0) != pdTRUE) {
        s_n_drop++;
    }
}

// ---------------------------------------------------------------------------
// Wi-Fi
// ---------------------------------------------------------------------------
static void parse_ies(const uint8_t *ie, int len, obs_t *o, bool from_ap)
{
    while (len >= 2) {
        uint8_t id = ie[0], l = ie[1];
        if (l + 2 > len) {
            break;
        }
        if (id == 0) {   // SSID
            bool blank = true;
            for (int i = 0; i < l; i++) {
                if (ie[2 + i]) {
                    blank = false;
                    break;
                }
            }
            if (blank) {
                if (from_ap) {
                    o->flags |= F_HIDDEN;
                }
            } else if (l <= 32) {
                memcpy(o->name, ie + 2, l);
                o->name_len = l;
                o->have |= H_NAME;
                if (!from_ap) {
                    o->flags |= F_PROBE;
                }
            }
        } else if (id == 3 && l == 1 && from_ap && ie[2] >= 1 && ie[2] <= 14) {   // DS parameter set
            o->ch = ie[2];
        }
        ie += 2 + l;
        len -= 2 + l;
    }
}

static void wifi_promisc_cb(void *buf, wifi_promiscuous_pkt_type_t type)
{
    if (!s_wifi_on || (type != WIFI_PKT_MGMT && type != WIFI_PKT_DATA)) {
        return;
    }
    const wifi_promiscuous_pkt_t *p = buf;
    int len = p->rx_ctrl.sig_len;
    if (len > 4) {
        len -= 4;   // FCS
    }
    if (len < 24) {
        return;
    }
    const uint8_t *f = p->payload;
    uint8_t ftype = (f[0] >> 2) & 3, sub = f[0] >> 4, ds = f[1] & 3;
    const uint8_t *a1 = f + 4, *a2 = f + 10, *a3 = f + 16;
    if (a2[0] & 1) {
        return;   // a group address can't be the transmitter
    }
    s_n_wifi++;

    // The signal belongs to the transmitter, which is always address 2.
    obs_t o = { 0 };
    memcpy(o.mac, a2, 6);
    o.rssi = (int8_t)p->rx_ctrl.rssi;
    o.ch = p->rx_ctrl.channel;
    const uint8_t *bssid = NULL;

    if (ftype == 0) {                              // management: address 3 is the BSSID
        bool from_ap = memcmp(a2, a3, 6) == 0;
        if (sub == 8 || sub == 5) {                // beacon / probe response
            o.kind = K_AP;
            o.have |= H_BEACON;
            if (len >= 36) {
                if ((f[34] | (f[35] << 8)) & 0x10) {
                    o.flags |= F_PRIVACY;
                }
                parse_ies(f + 36, len - 36, &o, true);
            }
        } else if (sub == 4) {                     // probe request
            o.kind = K_CLIENT;
            parse_ies(f + 24, len - 24, &o, false);
        } else {
            o.kind = from_ap ? K_AP : K_CLIENT;
            if (!from_ap && !(a3[0] & 1)) {
                bssid = a3;
            }
        }
    } else if (ftype == 2) {                       // data
        switch (ds) {
        case 1:                                    // to DS: client -> AP (addr1 = BSSID)
            o.kind = K_CLIENT;
            bssid = a1;
            break;
        case 2:                                    // from DS: AP -> client
            o.kind = K_AP;
            break;
        case 0:                                    // IBSS / direct: addr3 = BSSID
            o.kind = memcmp(a2, a3, 6) == 0 ? K_AP : K_CLIENT;
            if (o.kind == K_CLIENT && !(a3[0] & 1)) {
                bssid = a3;
            }
            break;
        default:                                   // WDS / mesh: skip
            return;
        }
    } else {
        return;
    }
    if (bssid) {
        memcpy(o.bssid, bssid, 6);
        o.have |= H_BSSID;
    }
    post_obs(&o);
}

static void hop_task(void *arg)
{
    static const uint8_t order[] = { 1, 6, 11, 2, 7, 12, 3, 8, 13, 4, 9, 5, 10 };
    int idx = 0;
    uint8_t cur = 0;
    while (true) {
        uint16_t mask = s_chan_mask;
        for (int k = 0; k < (int)sizeof(order); k++) {
            uint8_t c = order[(idx + k) % sizeof(order)];
            if (mask & (1u << c)) {
                idx = (idx + k + 1) % sizeof(order);
                if (c != cur && s_wifi_on) {
                    esp_wifi_set_channel(c, WIFI_SECOND_CHAN_NONE);
                    cur = c;
                    s_cur_ch = c;
                }
                break;
            }
        }
        vTaskDelay(pdMS_TO_TICKS(s_dwell_ms));
    }
}

static void wifi_start(void)
{
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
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
// BLE: passive scan via raw HCI (same approach as sniffer mode)
// ---------------------------------------------------------------------------
static SemaphoreHandle_t s_hci_cmd_done;

static void ble_adv(uint8_t evt_type, uint8_t addr_type, const uint8_t addr[6], const uint8_t *d, uint8_t dlen,
                    int8_t rssi)
{
    if (rssi == 127) {   // "not available"
        return;
    }
    s_n_ble++;
    obs_t o = { 0 };
    o.kind = K_BLE;
    for (int i = 0; i < 6; i++) {
        o.mac[i] = addr[5 - i];   // HCI is little endian
    }
    o.rssi = rssi;
    if (addr_type & 1) {
        o.flags |= F_BLE_RANDOM;
    }
    if (evt_type == 0x00 || evt_type == 0x01) {
        o.flags |= F_BLE_CONN;
    }
    bool have_complete_name = false;
    for (int i = 0; i + 1 < dlen;) {
        uint8_t l = d[i];
        if (l == 0 || i + 1 + l > dlen) {
            break;
        }
        uint8_t t = d[i + 1];
        const uint8_t *v = d + i + 2;
        int vl = l - 1;
        switch (t) {
        case 0x08:   // shortened local name
        case 0x09:   // complete local name
            if (vl > 0 && (t == 0x09 || !have_complete_name)) {
                int n = vl < (int)sizeof(o.name) ? vl : (int)sizeof(o.name);
                memcpy(o.name, v, n);
                o.name_len = n;
                o.have |= H_NAME;
                have_complete_name = t == 0x09;
            }
            break;
        case 0xFF:   // manufacturer specific data
            if (vl >= 2) {
                o.company = v[0] | (v[1] << 8);
                o.msub = vl >= 3 ? v[2] : 0xFF;
                o.have |= H_MFG;
            }
            break;
        case 0x02:   // 16-bit service UUIDs (incomplete / complete)
        case 0x03:
            if (vl >= 2 && !(o.have & H_SVC)) {
                o.svc = v[0] | (v[1] << 8);
                o.sdb = 0;
                o.have |= H_SVC;
            }
            break;
        case 0x16:   // 16-bit service data (more specific than the UUID list)
            if (vl >= 2) {
                o.svc = v[0] | (v[1] << 8);
                o.sdb = vl >= 3 ? v[2] : 0;
                o.have |= H_SVC;
            }
            break;
        default:
            break;
        }
        i += 1 + l;
    }
    post_obs(&o);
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
        if (s_ble_on && lens[i] <= 31) {
            ble_adv(types[i], addr_types[i], addrs + 6 * i, data, lens[i], rssis[i]);
        }
        data += lens[i];
    }
}

static int vhci_recv(uint8_t *data, uint16_t len)
{
    if (len < 3 || data[0] != 0x04) {
        return 0;
    }
    uint8_t evt = data[1];
    if (evt == 0x0E || evt == 0x0F) {
        xSemaphoreGive(s_hci_cmd_done);
    } else if (evt == 0x3E && len >= 4 && data[3] == 0x02) {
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

static void ble_scan_enable(bool on)
{
    const uint8_t en[2] = { on ? 1 : 0, 0x00 };   // no duplicate filtering: every report counts
    hci_cmd(0x200C, en, sizeof(en));
}

static void ble_start(void)
{
    s_hci_cmd_done = xSemaphoreCreateBinary();
    esp_bt_controller_config_t cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_bt_controller_init(&cfg));
    ESP_ERROR_CHECK(esp_bt_controller_enable(ESP_BT_MODE_BLE));
    ESP_ERROR_CHECK(esp_vhci_host_register_callback(&s_vhci_cb));

    hci_cmd(0x0C03, NULL, 0);                                                    // Reset
    const uint8_t evmask[8] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x3F };
    hci_cmd(0x0C01, evmask, sizeof(evmask));                                     // Set Event Mask
    const uint8_t le_mask[8] = { 0x1F, 0, 0, 0, 0, 0, 0, 0 };
    hci_cmd(0x2001, le_mask, sizeof(le_mask));                                   // LE Set Event Mask
    // Passive scan (never transmits): interval 100 ms, window 50 ms, leaving air time for Wi-Fi.
    const uint8_t scan_params[7] = { 0x00, 0xA0, 0x00, 0x50, 0x00, 0x00, 0x00 };
    hci_cmd(0x200B, scan_params, sizeof(scan_params));                           // LE Set Scan Parameters
    ble_scan_enable(true);
}

// ---------------------------------------------------------------------------
// Device table
// ---------------------------------------------------------------------------
static hdev_t *find_or_add(const obs_t *o, uint32_t now)
{
    bool ble = o->kind == K_BLE;
    hdev_t *free_slot = NULL, *oldest = NULL;
    for (int i = 0; i < MAX_DEV; i++) {
        hdev_t *d = &s_dev[i];
        if (!d->kind) {
            if (!free_slot) {
                free_slot = d;
            }
            continue;
        }
        if ((d->kind == K_BLE) == ble && memcmp(d->mac, o->mac, 6) == 0) {
            return d;
        }
        if (!oldest || (int32_t)(d->last_ms - oldest->last_ms) < 0) {
            oldest = d;
        }
    }
    hdev_t *d = free_slot ? free_slot : oldest;   // full: forget the longest-silent device
    memset(d, 0, sizeof(*d));
    memcpy(d->mac, o->mac, 6);
    d->kind = o->kind;
    d->first_ms = now;
    d->rssi_max = -128;
    d->avg_x16 = o->rssi * 16;
    return d;
}

static void ingest(const obs_t *o)
{
    uint32_t now = now_ms();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    hdev_t *d = find_or_add(o, now);
    if (o->kind == K_AP || d->kind != K_AP) {   // once seen acting as an AP, it stays one
        d->kind = o->kind;
    }
    d->rssi = o->rssi;
    if (o->rssi > d->rssi_max) {
        d->rssi_max = o->rssi;
    }
    d->avg_x16 += (int16_t)((o->rssi * 16 - d->avg_x16) / 4);
    d->last_ms = now;
    d->pkts++;
    if (o->ch) {
        d->ch = o->ch;
    }
    if (o->kind == K_BLE) {
        d->flags = o->flags;
    } else if (o->have & H_BEACON) {
        d->flags = o->flags;                       // privacy / hidden as the AP announces them
    }
    // A probe request's SSID names a client; it never replaces an AP's own SSID.
    if ((o->have & H_NAME) && o->kind == d->kind) {
        memcpy(d->name, o->name, o->name_len);
        d->name[o->name_len] = 0;
        if (o->flags & F_PROBE) {
            d->flags |= F_PROBE;
        }
    }
    if (o->have & H_BSSID) {
        memcpy(d->bssid, o->bssid, 6);
        d->has_bssid = 1;
    }
    if (o->have & H_MFG) {
        d->company = o->company;
        d->msub = o->msub;
    }
    if (o->have & H_SVC) {
        d->svc = o->svc;
        d->sdb = o->sdb;
    }
    if (s_target_set && (o->kind == K_BLE) == s_target_ble && memcmp(o->mac, s_target_mac, 6) == 0) {
        sample_t *s = &s_samples[s_target_seq % TARGET_SAMPLES];
        s->ms = now;
        s->rssi = o->rssi;
        s_target_seq++;
    }
    xSemaphoreGive(s_lock);
}

static void ingest_task(void *arg)
{
    obs_t o;
    while (true) {
        if (xQueueReceive(s_obs_q, &o, portMAX_DELAY) == pdTRUE) {
            ingest(&o);
        }
    }
}

// ---------------------------------------------------------------------------
// HTTP
// ---------------------------------------------------------------------------
extern const char hunter_html_start[] asm("_binary_hunter_html_start");
extern const char hunter_html_end[] asm("_binary_hunter_html_end");

// Small output buffer streamed to the client in chunks. The server runs handlers one at
// a time, so a single static buffer is enough.
static char s_out[2048];
static size_t s_out_len;

static void out_flush(httpd_req_t *req)
{
    if (s_out_len) {
        httpd_resp_send_chunk(req, s_out, s_out_len);
        s_out_len = 0;
    }
}

static void out_raw(httpd_req_t *req, const char *s, size_t n)
{
    if (s_out_len + n > sizeof(s_out)) {
        out_flush(req);
    }
    if (n > sizeof(s_out)) {
        httpd_resp_send_chunk(req, s, n);
        return;
    }
    memcpy(s_out + s_out_len, s, n);
    s_out_len += n;
}

static void out_str(httpd_req_t *req, const char *s)
{
    out_raw(req, s, strlen(s));
}

static void out_fmt(httpd_req_t *req, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void out_fmt(httpd_req_t *req, const char *fmt, ...)
{
    char tmp[192];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n > 0) {
        out_raw(req, tmp, n < (int)sizeof(tmp) ? (size_t)n : sizeof(tmp) - 1);
    }
}

// JSON string; names come straight off the air, so escape everything that could break it.
static void out_json_str(httpd_req_t *req, const char *s)
{
    char tmp[33 * 6 + 3];
    size_t n = 0;
    tmp[n++] = '"';
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') {
            tmp[n++] = '\\';
            tmp[n++] = (char)c;
        } else if (c < 0x20 || c == 0x7F) {
            n += snprintf(tmp + n, sizeof(tmp) - n, "\\u%04x", c);
        } else {
            tmp[n++] = (char)c;
        }
    }
    tmp[n++] = '"';
    out_raw(req, tmp, n);
}

static void out_status(httpd_req_t *req, int ndev)
{
    out_fmt(req,
            "\"st\":{\"up\":%lu,\"ch\":%u,\"mask\":%u,\"dwell\":%u,\"wifi\":%d,\"ble\":%d,"
            "\"nw\":%lu,\"nb\":%lu,\"drop\":%lu,\"n\":%d,\"heap\":%lu}",
            (unsigned long)now_ms(), s_cur_ch, s_chan_mask, s_dwell_ms, s_wifi_on, s_ble_on,
            (unsigned long)s_n_wifi, (unsigned long)s_n_ble, (unsigned long)s_n_drop, ndev,
            (unsigned long)esp_get_free_heap_size());
}

// [mac,kind,rssi,max,avg,ch,age,pkts,flags,name,bssid,company,msub,svc,sdb,firstAge]
static void out_dev(httpd_req_t *req, const hdev_t *d, uint32_t now)
{
    out_fmt(req, "[\"%02X%02X%02X%02X%02X%02X\",%u,%d,%d,%d,%u,%lu,%lu,%u,", d->mac[0], d->mac[1], d->mac[2],
            d->mac[3], d->mac[4], d->mac[5], d->kind, d->rssi, d->rssi_max, (d->avg_x16 - 8) / 16, d->ch,
            (unsigned long)(now - d->last_ms), (unsigned long)d->pkts, d->flags);
    out_json_str(req, d->name);
    if (d->has_bssid) {
        out_fmt(req, ",\"%02X%02X%02X%02X%02X%02X\"", d->bssid[0], d->bssid[1], d->bssid[2], d->bssid[3],
                d->bssid[4], d->bssid[5]);
    } else {
        out_str(req, ",\"\"");
    }
    out_fmt(req, ",%u,%u,%u,%u,%lu]", d->company, d->msub, d->svc, d->sdb, (unsigned long)(now - d->first_ms));
}

static void json_headers(httpd_req_t *req)
{
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
}

static bool query_u32(httpd_req_t *req, const char *key, uint32_t *out)
{
    char q[128], v[24];
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK ||
        httpd_query_key_value(q, key, v, sizeof(v)) != ESP_OK) {
        return false;
    }
    char *end;
    unsigned long x = strtoul(v, &end, 10);
    if (end == v) {
        return false;
    }
    *out = (uint32_t)x;
    return true;
}

static bool parse_mac(const char *s, uint8_t mac[6])
{
    int n = 0;
    for (; *s && n < 12; s++) {
        int v;
        if (*s >= '0' && *s <= '9') {
            v = *s - '0';
        } else if (*s >= 'a' && *s <= 'f') {
            v = *s - 'a' + 10;
        } else if (*s >= 'A' && *s <= 'F') {
            v = *s - 'A' + 10;
        } else {
            continue;   // separators
        }
        if (n % 2 == 0) {
            mac[n / 2] = (uint8_t)(v << 4);
        } else {
            mac[n / 2] |= (uint8_t)v;
        }
        n++;
    }
    return n == 12;
}

static esp_err_t root_get(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    // EMBED_TXTFILES appends a NUL terminator; don't send it.
    return httpd_resp_send(req, hunter_html_start, hunter_html_end - hunter_html_start - 1);
}

#define COPY_CHUNK 16

static esp_err_t devices_get(httpd_req_t *req)
{
    static hdev_t chunk[COPY_CHUNK];
    uint32_t max_age = 0;
    query_u32(req, "age", &max_age);

    json_headers(req);
    s_out_len = 0;

    int ndev = 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int i = 0; i < MAX_DEV; i++) {
        ndev += s_dev[i].kind != 0;
    }
    xSemaphoreGive(s_lock);

    out_str(req, "{");
    out_status(req, ndev);
    out_str(req, ",\"d\":[");
    bool first = true;
    for (int base = 0; base < MAX_DEV; base += COPY_CHUNK) {
        // Copy a few entries under the lock, then format without holding it.
        int n = 0;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        uint32_t now = now_ms();
        for (int i = base; i < base + COPY_CHUNK && i < MAX_DEV; i++) {
            if (s_dev[i].kind && (max_age == 0 || now - s_dev[i].last_ms <= max_age)) {
                chunk[n++] = s_dev[i];
            }
        }
        xSemaphoreGive(s_lock);
        for (int i = 0; i < n; i++) {
            if (!first) {
                out_str(req, ",");
            }
            first = false;
            out_dev(req, &chunk[i], now);
        }
    }
    out_str(req, "]}");
    out_flush(req);
    return httpd_resp_send_chunk(req, NULL, 0);
}

static esp_err_t target_get(httpd_req_t *req)
{
    static sample_t samples[TARGET_SAMPLES];
    static hdev_t dev;

    char q[96], v[24];
    uint8_t mac[6];
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK ||
        httpd_query_key_value(q, "mac", v, sizeof(v)) != ESP_OK || !parse_mac(v, mac)) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "mac=<12 hex digits> required");
    }
    bool ble = httpd_query_key_value(q, "b", v, sizeof(v)) == ESP_OK && v[0] == '1';
    uint32_t since = 0;
    query_u32(req, "since", &since);

    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (!s_target_set || s_target_ble != ble || memcmp(s_target_mac, mac, 6) != 0) {
        s_target_set = true;
        s_target_ble = ble;
        memcpy(s_target_mac, mac, 6);
        s_target_seq = 0;
    }
    uint32_t seq = s_target_seq;
    uint32_t from = since > seq ? 0 : since;   // since > seq: the client was following an older target
    if (seq - from > TARGET_SAMPLES) {
        from = seq - TARGET_SAMPLES;
    }
    int ns = 0;
    for (uint32_t i = from; i < seq; i++) {
        samples[ns++] = s_samples[i % TARGET_SAMPLES];
    }
    bool found = false;
    for (int i = 0; i < MAX_DEV; i++) {
        if (s_dev[i].kind && (s_dev[i].kind == K_BLE) == ble && memcmp(s_dev[i].mac, mac, 6) == 0) {
            dev = s_dev[i];
            found = true;
            break;
        }
    }
    uint32_t now = now_ms();
    xSemaphoreGive(s_lock);

    json_headers(req);
    s_out_len = 0;
    out_str(req, "{");
    out_status(req, -1);
    out_fmt(req, ",\"seq\":%lu,\"s\":[", (unsigned long)seq);
    for (int i = 0; i < ns; i++) {
        out_fmt(req, "%s[%lu,%d]", i ? "," : "", (unsigned long)(now - samples[i].ms), samples[i].rssi);
    }
    out_str(req, "],\"d\":");
    if (found) {
        out_dev(req, &dev, now);
    } else {
        out_str(req, "null");
    }
    out_str(req, "}");
    out_flush(req);
    return httpd_resp_send_chunk(req, NULL, 0);
}

static esp_err_t ok_json(httpd_req_t *req)
{
    json_headers(req);
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

static esp_err_t target_clear_post(httpd_req_t *req)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_target_set = false;
    s_target_seq = 0;
    xSemaphoreGive(s_lock);
    return ok_json(req);
}

static esp_err_t radio_post(httpd_req_t *req)
{
    uint32_t v;
    if (query_u32(req, "mask", &v)) {
        v &= ALL_CHANNELS;
        if (!v) {
            return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "pick at least one channel");
        }
        s_chan_mask = (uint16_t)v;
    }
    if (query_u32(req, "dwell", &v)) {
        s_dwell_ms = (uint16_t)(v < 50 ? 50 : v > 5000 ? 5000 : v);
    }
    if (query_u32(req, "wifi", &v)) {
        s_wifi_on = v != 0;
    }
    if (query_u32(req, "ble", &v)) {
        s_ble_on = v != 0;
    }
    return ok_json(req);
}

static esp_err_t clear_post(httpd_req_t *req)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    memset(s_dev, 0, sizeof(s_dev));
    xSemaphoreGive(s_lock);
    return ok_json(req);
}

static void http_start(void)
{
    httpd_handle_t h = NULL;
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.stack_size = 6144;
    cfg.lru_purge_enable = true;
    cfg.max_uri_handlers = 8;
    ESP_ERROR_CHECK(httpd_start(&h, &cfg));
    static const httpd_uri_t uris[] = {
        { .uri = "/", .method = HTTP_GET, .handler = root_get },
        { .uri = "/api/devices", .method = HTTP_GET, .handler = devices_get },
        { .uri = "/api/target", .method = HTTP_GET, .handler = target_get },
        { .uri = "/api/target/clear", .method = HTTP_POST, .handler = target_clear_post },
        { .uri = "/api/radio", .method = HTTP_POST, .handler = radio_post },
        { .uri = "/api/clear", .method = HTTP_POST, .handler = clear_post },
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        httpd_register_uri_handler(h, &uris[i]);
    }
}

// ---------------------------------------------------------------------------
// LED: Geiger-style target indicator
// ---------------------------------------------------------------------------
static void led_update(void)
{
    static int last_key = -1;
    int key;
    int8_t rssi = -128;
    uint32_t age = UINT32_MAX;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool target = s_target_set;
    if (target && s_target_seq) {
        const sample_t *s = &s_samples[(s_target_seq - 1) % TARGET_SAMPLES];
        rssi = s->rssi;
        age = now_ms() - s->ms;
    }
    xSemaphoreGive(s_lock);

    if (!target) {
        key = 0;
    } else if (age > 5000) {
        key = 1;
    } else {
        // -95 dBm -> slow (1 s off), -35 dBm -> fast (40 ms off), in 5 dB steps
        int r = rssi < -95 ? -95 : rssi > -35 ? -35 : rssi;
        key = 2 + (r + 95) / 5;
    }
    if (key == last_key) {
        return;
    }
    last_key = key;
    if (key == 0) {
        led_set(40, 14, 0, 1, 0);           // dim orange: idle
    } else if (key == 1) {
        led_set(30, 0, 0, 1, 0);            // dim red: target not heard
    } else {
        int step = key - 2;                 // 0..12
        uint16_t off = (uint16_t)(1000 - step * 80);
        led_set(120, 45, 0, 40, off);
    }
}

// ---------------------------------------------------------------------------
void mode_hunter_run(void)
{
    s_lock = xSemaphoreCreateMutex();
    s_obs_q = xQueueCreate(OBS_QUEUE_LEN, sizeof(obs_t));
    led_update();

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    ESP_ERROR_CHECK(usb_netif_start(USB_PERSONALITY_NCM_HUNTER));
    http_start();

    xTaskCreate(ingest_task, "ingest", 3072, NULL, 5, NULL);
    wifi_start();
    ble_start();
    ESP_LOGI(TAG, "hunter running at http://" USB_NETIF_IP_STR "/");

    bool wifi_applied = true, ble_applied = true;
    while (true) {
        if (button_get(pdMS_TO_TICKS(100)) == BTN_CLICK) {
            app_switch_mode(APP_MODE_BLE);
        }
        if (s_wifi_on != wifi_applied) {
            wifi_applied = s_wifi_on;
            esp_wifi_set_promiscuous(wifi_applied);
        }
        if (s_ble_on != ble_applied) {
            ble_applied = s_ble_on;
            ble_scan_enable(ble_applied);
        }
        led_update();
    }
}
