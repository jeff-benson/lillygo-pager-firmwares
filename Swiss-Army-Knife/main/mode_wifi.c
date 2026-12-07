// Mode 1: USB Wi-Fi adapter.
//
// The pager enumerates as a CDC-NCM USB Ethernet adapter (driverless on macOS,
// Windows 11 and Linux). Wi-Fi is chosen on the pager itself; Ethernet frames are
// bridged at layer 2 between USB and the Wi-Fi station interface. The host's NCM
// interface is given the ESP32's station MAC address, so the access point sees a
// single ordinary client and the laptop gets its IP straight from the real router
// via DHCP. (Same technique as ESP-IDF's tusb_ncm example.)
//
// Mode 4: Wi-Fi Router. Same Wi-Fi screens, but the pager routes instead of bridging:
// the USB device is on the pager's own 10.0.0.0/24 network, NATed out through Wi-Fi,
// and uses the pager as its DNS server (with editable overrides). See router.c.

#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include "board.h"
#include "device/usbd_pvt.h"
#include "display.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_private/wifi.h"
#include "esp_wifi.h"
#include "freertos/event_groups.h"
#include "lwip/ip4_addr.h"
#include "modes.h"
#include "router.h"
#include "settings.h"
#include "tinyusb_net.h"
#include "tusb.h"
#include "ui.h"
#include "usb_personality.h"

static const char *TAG = "wifi_mode";

#define EV_CONNECTED    BIT0
#define EV_DISCONNECTED BIT1
#define SCAN_MAX        24

static EventGroupHandle_t s_events;
static volatile bool s_connected;
static volatile bool s_auto_reconnect;
static volatile uint8_t s_last_reason;
static char s_ssid[33];
static bool s_router;                       // Wi-Fi Router mode (else the layer-2 adapter)
static const char *s_title = "Wi-Fi Adapter";
static esp_netif_t *s_sta_netif;            // router mode only

static volatile uint32_t s_to_host_pkts, s_from_host_pkts;
static volatile uint64_t s_to_host_bytes, s_from_host_bytes;

// ---------------------------------------------------------------------------
// USB <-> Wi-Fi bridge
// ---------------------------------------------------------------------------
static void link_state_fn(void *arg)
{
    tud_network_link_state(0, arg != NULL);
}

static void set_usb_link(bool up)
{
    usbd_defer_func(link_state_fn, up ? (void *)1 : NULL, false);
}

// NCM asks for the initial link state when the host configures the interface.
// In router mode the USB network is the pager's own, so its link is always up.
bool tud_network_default_link_state_cb(void)
{
    return s_router || s_connected;
}

static esp_err_t usb_to_wifi(void *buffer, uint16_t len, void *ctx)
{
    if (s_connected) {
        esp_wifi_internal_tx(WIFI_IF_STA, buffer, len);
        s_from_host_pkts++;
        s_from_host_bytes += len;
    }
    return ESP_OK;
}

static void wifi_buf_free(void *eb, void *ctx)
{
    esp_wifi_internal_free_rx_buffer(eb);
}

static esp_err_t wifi_to_usb(void *buffer, uint16_t len, void *eb)
{
    if (tinyusb_net_send_sync(buffer, len, eb, pdMS_TO_TICKS(50)) != ESP_OK) {
        esp_wifi_internal_free_rx_buffer(eb);
    } else {
        s_to_host_pkts++;
        s_to_host_bytes += len;
    }
    return ESP_OK;
}

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (id == WIFI_EVENT_STA_CONNECTED) {
        ESP_LOGI(TAG, "connected");
        s_connected = true;
        if (!s_router) {
            esp_wifi_internal_reg_rxcb(WIFI_IF_STA, wifi_to_usb);
            set_usb_link(true);
        }
        xEventGroupSetBits(s_events, EV_CONNECTED);
    } else if (id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *d = data;
        s_last_reason = d->reason;
        ESP_LOGI(TAG, "disconnected, reason %d", d->reason);
        bool was_connected = s_connected;
        s_connected = false;
        if (!s_router) {
            esp_wifi_internal_reg_rxcb(WIFI_IF_STA, NULL);
            if (was_connected) {
                set_usb_link(false);
            }
        }
        xEventGroupSetBits(s_events, EV_DISCONNECTED);
        if (s_auto_reconnect) {
            esp_wifi_connect();
        }
    }
}

// ---------------------------------------------------------------------------
// Connecting
// ---------------------------------------------------------------------------
static const char *reason_text(uint8_t r)
{
    switch (r) {
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_MIC_FAILURE:
        return "Wrong password?";
    case WIFI_REASON_AUTH_FAIL:
    case WIFI_REASON_AUTH_EXPIRE:
    case WIFI_REASON_HANDSHAKE_TIMEOUT:
        return "AP didn't finish login";
    case WIFI_REASON_NO_AP_FOUND:
        return "Network not found";
    case WIFI_REASON_ASSOC_FAIL:
    case WIFI_REASON_CONNECTION_FAIL:
        return "Access point refused";
    default:
        return "Could not connect";
    }
}

// Only these reliably mean a wrong WPA2 password; timeouts (2, 204...) are retried.
static bool is_password_failure(uint8_t r)
{
    return r == WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT || r == WIFI_REASON_MIC_FAILURE;
}

static const char *auth_name(wifi_auth_mode_t m)
{
    switch (m) {
    case WIFI_AUTH_OPEN: return "open";
    case WIFI_AUTH_WEP: return "WEP";
    case WIFI_AUTH_WPA_PSK: return "WPA";
    case WIFI_AUTH_WPA2_PSK: return "WPA2";
    case WIFI_AUTH_WPA_WPA2_PSK: return "WPA/WPA2";
    case WIFI_AUTH_WPA3_PSK: return "WPA3";
    case WIFI_AUTH_WPA2_WPA3_PSK: return "WPA2/WPA3";
    case WIFI_AUTH_WPA2_ENTERPRISE: return "Enterprise";
    default: return "other";
    }
}

static void disconnect_now(void)
{
    s_auto_reconnect = false;
    if (s_connected) {
        xEventGroupClearBits(s_events, EV_DISCONNECTED);
        esp_wifi_disconnect();
        xEventGroupWaitBits(s_events, EV_DISCONNECTED, pdTRUE, pdFALSE, pdMS_TO_TICKS(3000));
    } else {
        esp_wifi_disconnect();
    }
}

static bool connect_to(const char *ssid, const char *pass)
{
    disconnect_now();

    wifi_config_t cfg = {0};
    strlcpy((char *)cfg.sta.ssid, ssid, sizeof(cfg.sta.ssid));
    strlcpy((char *)cfg.sta.password, pass, sizeof(cfg.sta.password));
    cfg.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    cfg.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    cfg.sta.pmf_cfg.capable = true;
    cfg.sta.threshold.authmode = pass[0] ? WIFI_AUTH_WEP : WIFI_AUTH_OPEN;
    esp_wifi_set_config(WIFI_IF_STA, &cfg);

#define ATTEMPTS 5
    uint8_t reasons[ATTEMPTS];
    int tried = 0, pw_fails = 0;
    for (int attempt = 1; attempt <= ATTEMPTS; attempt++) {
        char line[48];
        snprintf(line, sizeof(line), "Attempt %d of %d", attempt, ATTEMPTS);
        const char *lines[] = { "Connecting...", ssid, line };
        ui_message(s_title, lines, 3, COL_YELLOW);
        ui_footer(NULL);

        xEventGroupClearBits(s_events, EV_CONNECTED | EV_DISCONNECTED);
        esp_wifi_connect();
        EventBits_t b = xEventGroupWaitBits(s_events, EV_CONNECTED | EV_DISCONNECTED, pdTRUE, pdFALSE,
                                            pdMS_TO_TICKS(20000));
        if (b & EV_CONNECTED) {
            strlcpy(s_ssid, ssid, sizeof(s_ssid));
            s_auto_reconnect = true;
            return true;
        }
        if (!(b & EV_DISCONNECTED)) {
            esp_wifi_disconnect();
            s_last_reason = WIFI_REASON_CONNECTION_FAIL;
        }
        reasons[tried++] = s_last_reason;
        ESP_LOGW(TAG, "attempt %d failed, reason %d", attempt, s_last_reason);
        if (is_password_failure(s_last_reason) && ++pw_fails >= 2) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(1000 * attempt));   // back off: some APs rate-limit retries
    }

    // Diagnostics: every attempt's reason, what the AP looks like from here, free memory.
    char rs[40] = "Reasons:";
    for (int i = 0; i < tried; i++) {
        size_t l = strlen(rs);
        snprintf(rs + l, sizeof(rs) - l, " %d", reasons[i]);
    }
    char apinfo[48] = "AP not seen in scan";
    wifi_scan_config_t sc = { .ssid = (uint8_t *)ssid, .show_hidden = true };
    if (esp_wifi_scan_start(&sc, true) == ESP_OK) {
        uint16_t n = 1;
        wifi_ap_record_t rec;
        if (esp_wifi_scan_get_ap_records(&n, &rec) == ESP_OK && n > 0) {
            snprintf(apinfo, sizeof(apinfo), "ch %d  %d dBm  %s", rec.primary, rec.rssi, auth_name(rec.authmode));
        }
        esp_wifi_clear_ap_list();
    }
    char mem[48];
    snprintf(mem, sizeof(mem), "RAM free %uK (low %uK)",
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
             (unsigned)(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL) / 1024));
    const char *lines[] = { reason_text(s_last_reason), ssid, rs, apinfo, mem };
    ui_message(s_title, lines, 5, COL_RED);
    ui_footer("Press the dial");
    input_event_t ev;
    board_input_flush();
    while (board_input_get(&ev, portMAX_DELAY)) {
        if (ev.type == INPUT_BTN_CLICK || ev.type == INPUT_BTN_LONG ||
            (ev.type == INPUT_KEY && ev.pressed && ev.key == KEY_ENTER)) {
            break;
        }
    }
    return false;
}

// ---------------------------------------------------------------------------
// Scanning / choosing a network
// ---------------------------------------------------------------------------
typedef struct {
    char ssid[33];
    int8_t rssi;
    bool secure;
} net_t;

static int do_scan(net_t *nets, int max)
{
    const char *lines[] = { "Scanning for networks..." };
    ui_message(s_title, lines, 1, COL_YELLOW);
    ui_footer(NULL);

    wifi_scan_config_t sc = { .show_hidden = false };
    if (esp_wifi_scan_start(&sc, true) != ESP_OK) {
        return 0;
    }
    uint16_t n = 40;
    wifi_ap_record_t *recs = calloc(n, sizeof(wifi_ap_record_t));
    if (!recs) {
        esp_wifi_clear_ap_list();
        return 0;
    }
    esp_wifi_scan_get_ap_records(&n, recs);

    // Records arrive sorted by RSSI; keep the strongest entry per SSID.
    int count = 0;
    for (int i = 0; i < n && count < max; i++) {
        if (!recs[i].ssid[0]) {
            continue;
        }
        bool dup = false;
        for (int j = 0; j < count; j++) {
            if (strcmp(nets[j].ssid, (char *)recs[i].ssid) == 0) {
                dup = true;
                break;
            }
        }
        if (dup) {
            continue;
        }
        strlcpy(nets[count].ssid, (char *)recs[i].ssid, sizeof(nets[count].ssid));
        nets[count].rssi = recs[i].rssi;
        nets[count].secure = recs[i].authmode != WIFI_AUTH_OPEN;
        count++;
    }
    free(recs);
    return count;
}

static bool lookup_saved(const char *ssid, char *pass_out, size_t pass_len)
{
    wifi_cred_t saved[WIFI_SAVED_MAX];
    int n = settings_wifi_load(saved, WIFI_SAVED_MAX);
    for (int i = 0; i < n; i++) {
        if (strcmp(saved[i].ssid, ssid) == 0) {
            strlcpy(pass_out, saved[i].pass, pass_len);
            return true;
        }
    }
    return false;
}

// Try saved networks that are in range, strongest first.
static bool auto_connect(void)
{
    wifi_cred_t saved[WIFI_SAVED_MAX];
    if (settings_wifi_load(saved, WIFI_SAVED_MAX) == 0) {
        return false;
    }
    net_t nets[SCAN_MAX];
    int n = do_scan(nets, SCAN_MAX);
    for (int i = 0; i < n; i++) {
        char pass[65];
        if (lookup_saved(nets[i].ssid, pass, sizeof(pass))) {
            if (connect_to(nets[i].ssid, pass)) {
                return true;
            }
        }
    }
    return false;
}

// Interactive picker. Returns true once connected.
static bool choose_network(void)
{
    net_t nets[SCAN_MAX];
    static char labels[SCAN_MAX + 2][48];
    const char *items[SCAN_MAX + 2];

    while (true) {
        int n = do_scan(nets, SCAN_MAX);
        for (int i = 0; i < n; i++) {
            char pass[65];
            bool saved = lookup_saved(nets[i].ssid, pass, sizeof(pass));
            snprintf(labels[i], sizeof(labels[i]), "%-20.20s %4d %s%s", nets[i].ssid, nets[i].rssi,
                     nets[i].secure ? "L" : " ", saved ? "*" : "");
            items[i] = labels[i];
        }
        items[n] = "[ Rescan ]";
        items[n + 1] = "[ Hidden network... ]";

        int sel = ui_menu("Choose Wi-Fi", items, n + 2, 0, "Turn: select  Press: join  Hold: leave  L=locked *=saved");
        if (sel < 0) {
            mode_leave_prompt(s_title);
            continue;
        }
        if (sel == n) {
            continue;
        }

        char ssid[33] = {0};
        char pass[65] = {0};
        bool secure = true;
        if (sel == n + 1) {
            if (!ui_text_input("Hidden network", "Network name (SSID):", ssid, sizeof(ssid), false) || !ssid[0]) {
                continue;
            }
        } else {
            strlcpy(ssid, nets[sel].ssid, sizeof(ssid));
            secure = nets[sel].secure;
        }

        if (secure) {
            lookup_saved(ssid, pass, sizeof(pass));
            char prompt[64];
            snprintf(prompt, sizeof(prompt), "Password for %.30s:", ssid);
            // Shown in the clear: with the pager's modifier keys a masked field hides typos.
            if (!ui_text_input("Wi-Fi password", prompt, pass, sizeof(pass), false)) {
                continue;
            }
        }
        if (connect_to(ssid, pass)) {
            settings_wifi_save(ssid, pass);
            return true;
        }
    }
}

// ---------------------------------------------------------------------------
// Status screen
// ---------------------------------------------------------------------------
static void fmt_bytes(char *out, size_t len, uint64_t b)
{
    if (b < 10 * 1024) {
        snprintf(out, len, "%llu B", (unsigned long long)b);
    } else if (b < 10ULL * 1024 * 1024) {
        snprintf(out, len, "%llu KB", (unsigned long long)(b / 1024));
    } else {
        snprintf(out, len, "%llu MB", (unsigned long long)(b / (1024 * 1024)));
    }
}

static void status_line(int row, const char *label, const char *value, uint16_t color)
{
    int y = UI_BODY_Y + 4 + row * 26;
    display_fill(0, y, DISP_W, 20, COL_BLACK);
    display_text(14, y, label, COL_GREY, COL_BLACK, 2);
    display_text(14 + 9 * 16, y, value, color, COL_BLACK, 2);
}

static void ip_str(char *out, size_t len, uint32_t ip)
{
    esp_ip4_addr_t a = { .addr = ip };
    snprintf(out, len, IPSTR, IP2STR(&a));
}

static void draw_router_status(bool full)
{
    if (full) {
        ui_header(s_title, NULL);
        ui_body_clear();
        ui_footer("Press: network / DNS overrides   Hold: leave mode");
    }
    char v[48], a[20], b[20];
    router_stats_t st;
    router_get_stats(&st);
    wifi_ap_record_t ap;
    bool have_ap = s_connected && esp_wifi_sta_get_ap_info(&ap) == ESP_OK;
    esp_netif_ip_info_t ipi = { 0 };
    bool have_ip = s_connected && esp_netif_get_ip_info(s_sta_netif, &ipi) == ESP_OK && ipi.ip.addr;

    if (have_ap) {
        snprintf(v, sizeof(v), "%.15s %d", s_ssid, ap.rssi);
    }
    status_line(0, "Wi-Fi", have_ap ? v : "reconnecting...", have_ap ? COL_GREEN : COL_YELLOW);
    if (have_ip) {
        ip_str(v, sizeof(v), ipi.ip.addr);
    }
    status_line(1, "Internet", have_ip ? v : (s_connected ? "getting IP..." : "-"), have_ip ? COL_WHITE : COL_YELLOW);
    bool mounted = usb_personality_mounted();
    if (mounted && st.client_ip) {
        ip_str(v, sizeof(v), st.client_ip);
    } else {
        snprintf(v, sizeof(v), "%s", mounted ? "connected" : "plug in USB-C");
    }
    status_line(2, "Device", v, mounted ? COL_GREEN : COL_YELLOW);
    fmt_bytes(a, sizeof(a), st.to_host_bytes);
    fmt_bytes(b, sizeof(b), st.from_host_bytes);
    snprintf(v, sizeof(v), "%s / %s", a, b);
    status_line(3, "Down/Up", v, COL_WHITE);
    snprintf(v, sizeof(v), "%lu q %lu ovr %lu err", (unsigned long)st.dns_queries,
             (unsigned long)st.dns_overridden, (unsigned long)st.dns_failed);
    status_line(4, "DNS", v, COL_WHITE);
    if (st.upstream) {
        ip_str(a, sizeof(a), st.upstream);
        snprintf(v, sizeof(v), "%s%s", a, st.upstream_manual ? "" : " (auto)");
    } else {
        snprintf(v, sizeof(v), "none yet");
    }
    status_line(5, "Upstream", v, st.upstream ? COL_GREY : COL_YELLOW);
}

// --- DNS override editor ------------------------------------------------------
static bool parse_ip(const char *s, uint32_t *out)
{
    ip4_addr_t a;
    if (!ip4addr_aton(s, &a)) {
        return false;
    }
    *out = a.addr;
    return true;
}

static bool valid_name(const char *n)
{
    if (!n[0]) {
        return false;
    }
    for (const char *c = n; *c; c++) {
        if (!(isalnum((unsigned char)*c) || *c == '.' || *c == '-' || *c == '_' || (*c == '*' && c == n))) {
            return false;
        }
    }
    return n[0] != '*' || n[1] == '.';
}

// Edits one entry in place. Returns false if cancelled.
static bool edit_override(dns_override_t *o)
{
    char name[64], ip[16];
    strlcpy(name, o->name, sizeof(name));
    while (true) {
        if (!ui_text_input("DNS override", "Name (*.x.com = subdomains):", name, sizeof(name), false)) {
            return false;
        }
        if (valid_name(name)) {
            break;
        }
        const char *lines[] = { "Not a valid name", "Letters, digits, - . _", "and an optional leading *." };
        ui_message("DNS override", lines, 3, COL_RED);
        vTaskDelay(pdMS_TO_TICKS(1800));
    }
    if (o->name[0]) {
        ip_str(ip, sizeof(ip), o->ip);
    } else {
        ip[0] = 0;
    }
    while (true) {
        if (!ui_text_input("DNS override", "IPv4 (0.0.0.0 = block):", ip, sizeof(ip), false)) {
            return false;
        }
        uint32_t v;
        if (parse_ip(ip, &v)) {
            for (char *c = name; *c; c++) {
                *c = (char)tolower((unsigned char)*c);
            }
            strlcpy(o->name, name, sizeof(o->name));
            o->ip = v;
            return true;
        }
        const char *lines[] = { "Not an IPv4 address", "e.g. 192.168.1.20" };
        ui_message("DNS override", lines, 2, COL_RED);
        vTaskDelay(pdMS_TO_TICKS(1500));
    }
}

static void dns_overrides_menu(void)
{
    dns_override_t list[DNS_OVERRIDE_MAX];
    static char labels[DNS_OVERRIDE_MAX][56];
    const char *items[DNS_OVERRIDE_MAX + 1];
    int sel = 0;
    while (true) {
        int n = settings_dns_load(list, DNS_OVERRIDE_MAX);
        for (int i = 0; i < n; i++) {
            char ip[16];
            if (list[i].ip) {
                ip_str(ip, sizeof(ip), list[i].ip);
            } else {
                strlcpy(ip, "blocked", sizeof(ip));
            }
            // 29 characters fit: as much of the name as the address leaves room for.
            int room = 28 - (int)strlen(ip);
            snprintf(labels[i], sizeof(labels[i]), "%-*.*s %s", room, room, list[i].name, ip);
            items[i] = labels[i];
        }
        int count = n;
        if (n < DNS_OVERRIDE_MAX) {
            items[count++] = "[ Add override ]";
        }
        sel = ui_menu("DNS overrides", items, count, sel, "Press: add / edit   Hold: back");
        if (sel < 0) {
            return;
        }
        if (sel == n) {
            dns_override_t o = { 0 };
            if (edit_override(&o)) {
                // Replace an existing entry for the same name, else append.
                int at = n;
                for (int i = 0; i < n; i++) {
                    if (strcmp(list[i].name, o.name) == 0) {
                        at = i;
                    }
                }
                list[at] = o;
                settings_dns_store(list, at == n ? n + 1 : n);
                router_reload_dns();
            }
            continue;
        }
        const char *acts[] = { "Edit", "Delete", "Back" };
        int act = ui_menu(list[sel].name, acts, 3, 0, NULL);
        if (act == 0) {
            if (edit_override(&list[sel])) {
                settings_dns_store(list, n);
                router_reload_dns();
            }
        } else if (act == 1) {
            memmove(&list[sel], &list[sel + 1], sizeof(dns_override_t) * (n - sel - 1));
            settings_dns_store(list, n - 1);
            router_reload_dns();
            if (sel > 0) {
                sel--;
            }
        }
    }
}

static void upstream_menu(void)
{
    uint32_t cur = settings_dns_upstream();
    char custom[40];
    if (cur) {
        char ip[16];
        ip_str(ip, sizeof(ip), cur);
        snprintf(custom, sizeof(custom), "Custom: %s", ip);
    } else {
        strlcpy(custom, "Custom server...", sizeof(custom));
    }
    const char *items[] = { "Automatic (from Wi-Fi)", custom };
    int sel = ui_menu("Upstream DNS", items, 2, cur ? 1 : 0, "Names without an override are asked here");
    if (sel == 0) {
        settings_set_dns_upstream(0);
    } else if (sel == 1) {
        char ip[16] = "1.1.1.1";
        if (cur) {
            ip_str(ip, sizeof(ip), cur);
        }
        uint32_t v;
        if (ui_text_input("Upstream DNS", "DNS server IPv4 address:", ip, sizeof(ip), false) && parse_ip(ip, &v) && v) {
            settings_set_dns_upstream(v);
        }
    }
    router_reload_dns();
}

static void draw_status(bool full)
{
    if (full) {
        ui_header(s_title, NULL);
        ui_body_clear();
        ui_footer("Press: switch/forget network   Hold: leave mode");
    }
    char v[48], a[20], b[20];
    wifi_ap_record_t ap;
    bool have_ap = s_connected && esp_wifi_sta_get_ap_info(&ap) == ESP_OK;

    status_line(0, "Wi-Fi", s_connected ? s_ssid : "reconnecting...", s_connected ? COL_GREEN : COL_YELLOW);
    if (have_ap) {
        snprintf(v, sizeof(v), "%d dBm  ch %d", ap.rssi, ap.primary);
    } else {
        snprintf(v, sizeof(v), "-");
    }
    status_line(1, "Signal", v, COL_WHITE);
    bool mounted = usb_personality_mounted();
    status_line(2, "Computer", mounted ? "connected (USB)" : "plug in USB-C", mounted ? COL_GREEN : COL_YELLOW);
    fmt_bytes(a, sizeof(a), s_to_host_bytes);
    fmt_bytes(b, sizeof(b), s_from_host_bytes);
    snprintf(v, sizeof(v), "%s", a);
    status_line(3, "Download", v, COL_WHITE);
    snprintf(v, sizeof(v), "%s", b);
    status_line(4, "Upload", v, COL_WHITE);
    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(v, sizeof(v), "%02x:%02x:%02x:%02x:%02x:%02x", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    status_line(5, "MAC", v, COL_GREY);
}

static void redraw(bool full)
{
    if (s_router) {
        draw_router_status(full);
    } else {
        draw_status(full);
    }
}

static void status_loop(void)
{
    redraw(true);
    board_input_flush();
    while (true) {
        input_event_t ev;
        if (!board_input_get(&ev, pdMS_TO_TICKS(1000))) {
            redraw(false);
            continue;
        }
        if (ev.type == INPUT_BTN_LONG) {
            mode_leave_prompt(s_title);
            redraw(true);
        } else if (ev.type == INPUT_BTN_CLICK || (ev.type == INPUT_KEY && ev.pressed && ev.key == KEY_ENTER)) {
            char forget[64];
            snprintf(forget, sizeof(forget), "Forget \"%.24s\"", s_ssid);
            const char *items[] = { "Switch network", forget, "Back", "DNS overrides", "Upstream DNS" };
            int sel = ui_menu(s_router ? "Router options" : "Wi-Fi options", items, s_router ? 5 : 3, 2, NULL);
            if (sel == 3) {
                dns_overrides_menu();
            } else if (sel == 4) {
                upstream_menu();
            }
            if (sel == 0) {
                disconnect_now();
                choose_network();
            } else if (sel == 1) {
                char q[64];
                snprintf(q, sizeof(q), "Forget %.24s?", s_ssid);
                if (ui_confirm("Forget network", q, false)) {
                    settings_wifi_forget(s_ssid);
                    disconnect_now();
                    choose_network();
                }
            }
            redraw(true);
        }
    }
}

// ---------------------------------------------------------------------------
void mode_wifi_adapter_run(void)
{
    s_events = xEventGroupCreate();

    // USB first so the computer sees the adapter immediately (link down until Wi-Fi is up).
    ESP_ERROR_CHECK(usb_personality_start(USB_PERSONALITY_NCM));
    tinyusb_net_config_t net_cfg = {
        .on_recv_callback = usb_to_wifi,
        .free_tx_buffer = wifi_buf_free,
    };
    esp_read_mac(net_cfg.mac_addr, ESP_MAC_WIFI_STA);
    ESP_ERROR_CHECK(tinyusb_net_init(&net_cfg));

    ESP_ERROR_CHECK(esp_event_loop_create_default());
    wifi_init_config_t wcfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&wcfg));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));   // credentials live in our own NVS list
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_start());
    esp_wifi_set_ps(WIFI_PS_NONE);   // lowest latency for a network adapter

    if (!auto_connect()) {
        choose_network();
    }
    status_loop();
}

// ---------------------------------------------------------------------------
void mode_wifi_router_run(void)
{
    s_router = true;
    s_title = "Wi-Fi Router";
    s_events = xEventGroupCreate();

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    s_sta_netif = esp_netif_create_default_wifi_sta();
    // USB first so the device gets its 10.0.0.x address right away.
    ESP_ERROR_CHECK(router_start(s_sta_netif));

    wifi_init_config_t wcfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&wcfg));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_start());
    esp_wifi_set_ps(WIFI_PS_NONE);

    if (!auto_connect()) {
        choose_network();
    }
    status_loop();
}
