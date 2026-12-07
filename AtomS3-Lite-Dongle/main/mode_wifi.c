// Wi-Fi mode: USB Wi-Fi adapter.
//
// The AtomS3 enumerates as a CDC-NCM USB Ethernet adapter (driverless on macOS,
// Windows 11 and Linux). Ethernet frames are bridged at layer 2 between USB and the
// Wi-Fi station interface; the host's NCM interface uses the ESP32's station MAC, so the
// router sees one ordinary client and hands the computer an IP address via DHCP.
// (Same technique as ESP-IDF's tusb_ncm example.)
//
// LED:
//   slow green blink   connected, bridging
//   fast yellow blink  connecting / reconnecting
//   slow purple blink  setup hotspot open (join AtomS3-Setup-XXXX from a phone)
// Button:
//   click              next mode (sniffer)
//   hold 2 s           open the setup hotspot (hold again to close it)

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "board.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_private/wifi.h"
#include "esp_wifi.h"
#include "freertos/event_groups.h"
#include "modes.h"
#include "portal.h"
#include "settings.h"
#include "tinyusb_net.h"
#include "tusb.h"
#include "usb_personality.h"

static const char *TAG = "wifi_mode";

#define EV_CONNECTED    BIT0
#define EV_DISCONNECTED BIT1

static EventGroupHandle_t s_events;
static volatile bool s_connected;
static volatile bool s_auto_reconnect;
static volatile uint8_t s_last_reason;
static char s_ssid[33];

#define LED_CONNECTED()  led_set(0, 90, 0, 500, 500)
#define LED_CONNECTING() led_set(90, 60, 0, 120, 120)
#define LED_PORTAL()     led_set(70, 0, 90, 900, 900)

// ---------------------------------------------------------------------------
// USB <-> Wi-Fi bridge
// ---------------------------------------------------------------------------
static void set_usb_link(bool up)
{
    usb_personality_set_net_link(up);
}

static esp_err_t usb_to_wifi(void *buffer, uint16_t len, void *ctx)
{
    if (s_connected) {
        esp_wifi_internal_tx(WIFI_IF_STA, buffer, len);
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
    }
    return ESP_OK;
}

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (id == WIFI_EVENT_STA_CONNECTED) {
        ESP_LOGI(TAG, "connected");
        esp_wifi_internal_reg_rxcb(WIFI_IF_STA, wifi_to_usb);
        s_connected = true;
        set_usb_link(true);
        xEventGroupSetBits(s_events, EV_CONNECTED);
    } else if (id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *d = data;
        s_last_reason = d->reason;
        ESP_LOGI(TAG, "disconnected, reason %d", d->reason);
        bool was_connected = s_connected;
        s_connected = false;
        esp_wifi_internal_reg_rxcb(WIFI_IF_STA, NULL);
        if (was_connected) {
            set_usb_link(false);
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
    case WIFI_REASON_AUTH_FAIL:
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_MIC_FAILURE:
        return "wrong password?";
    case WIFI_REASON_NO_AP_FOUND:
        return "network not found (2.4 GHz only)";
    case WIFI_REASON_ASSOC_FAIL:
    case WIFI_REASON_CONNECTION_FAIL:
        return "access point refused the connection";
    default:
        return "could not connect";
    }
}

static bool is_password_failure(uint8_t r)
{
    return r == WIFI_REASON_AUTH_FAIL || r == WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT ||
           r == WIFI_REASON_HANDSHAKE_TIMEOUT || r == WIFI_REASON_MIC_FAILURE;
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
    LED_CONNECTING();

    wifi_config_t cfg = {0};
    strlcpy((char *)cfg.sta.ssid, ssid, sizeof(cfg.sta.ssid));
    strlcpy((char *)cfg.sta.password, pass, sizeof(cfg.sta.password));
    cfg.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    cfg.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    cfg.sta.pmf_cfg.capable = true;
    cfg.sta.threshold.authmode = pass[0] ? WIFI_AUTH_WEP : WIFI_AUTH_OPEN;
    esp_wifi_set_config(WIFI_IF_STA, &cfg);

    for (int attempt = 1; attempt <= 3; attempt++) {
        xEventGroupClearBits(s_events, EV_CONNECTED | EV_DISCONNECTED);
        esp_wifi_connect();
        EventBits_t b = xEventGroupWaitBits(s_events, EV_CONNECTED | EV_DISCONNECTED, pdTRUE, pdFALSE,
                                            pdMS_TO_TICKS(20000));
        if (b & EV_CONNECTED) {
            strlcpy(s_ssid, ssid, sizeof(s_ssid));
            s_auto_reconnect = true;
            LED_CONNECTED();
            return true;
        }
        if (!(b & EV_DISCONNECTED)) {
            esp_wifi_disconnect();
            s_last_reason = WIFI_REASON_CONNECTION_FAIL;
        }
        if (is_password_failure(s_last_reason) && attempt >= 2) {
            break;
        }
    }
    led_flash(120, 0, 0, 600);
    return false;
}

// Try saved networks that are currently in range, strongest first.
static bool auto_connect(void)
{
    wifi_cred_t saved[WIFI_SAVED_MAX];
    int n_saved = settings_wifi_load(saved, WIFI_SAVED_MAX);
    if (n_saved == 0) {
        return false;
    }
    LED_CONNECTING();
    wifi_scan_config_t sc = { .show_hidden = true };
    uint16_t n = 0;
    wifi_ap_record_t *recs = NULL;
    if (esp_wifi_scan_start(&sc, true) == ESP_OK) {
        esp_wifi_scan_get_ap_num(&n);
        recs = calloc(n ? n : 1, sizeof(wifi_ap_record_t));
        if (recs) {
            esp_wifi_scan_get_ap_records(&n, recs);
        } else {
            esp_wifi_clear_ap_list();
            n = 0;
        }
    }
    bool ok = false;
    for (int i = 0; i < n && !ok; i++) {          // records are sorted by signal strength
        for (int j = 0; j < n_saved; j++) {
            if (strcmp((char *)recs[i].ssid, saved[j].ssid) == 0) {
                ok = connect_to(saved[j].ssid, saved[j].pass);
                break;
            }
        }
    }
    free(recs);
    return ok;
}

// ---------------------------------------------------------------------------
// Setup hotspot
// ---------------------------------------------------------------------------
// Runs the setup hotspot until a network connects (returns true) or, if `cancellable`,
// the user holds the button again (returns false). A click moves to the next mode.
static bool run_portal(bool cancellable)
{
    portal_set_status(s_connected ? "Currently connected. Pick a network to switch." : "");
    if (portal_start() != ESP_OK) {
        return false;
    }
    LED_PORTAL();
    while (true) {
        char ssid[33], pass[65];
        if (portal_get_submission(ssid, pass, pdMS_TO_TICKS(200))) {
            // Let the phone receive the "connecting" page before the AP channel may change.
            vTaskDelay(pdMS_TO_TICKS(1000));
            if (connect_to(ssid, pass)) {
                settings_wifi_save(ssid, pass);
                char msg[96];
                snprintf(msg, sizeof(msg), "Connected to %.32s. Setup hotspot closing.", ssid);
                portal_set_status(msg);
                vTaskDelay(pdMS_TO_TICKS(2000));
                portal_stop();
                return true;
            }
            char msg[128];
            snprintf(msg, sizeof(msg), "Could not join \"%.32s\": %s (reason %d). Try again.", ssid,
                     reason_text(s_last_reason), s_last_reason);
            portal_set_status(msg);
            LED_PORTAL();
        }
        switch (button_get(0)) {
        case BTN_CLICK:
            app_switch_mode(APP_MODE_SNIFFER);
            break;
        case BTN_LONG:
            if (cancellable) {
                portal_stop();
                if (s_connected) {
                    LED_CONNECTED();
                }
                return false;
            }
            break;
        default:
            break;
        }
    }
}

// ---------------------------------------------------------------------------
void mode_wifi_adapter_run(void)
{
    s_events = xEventGroupCreate();
    LED_CONNECTING();

    // USB first so the computer sees the adapter immediately (link down until Wi-Fi is up).
    ESP_ERROR_CHECK(usb_personality_start(USB_PERSONALITY_NCM));
    tinyusb_net_config_t net_cfg = {
        .on_recv_callback = usb_to_wifi,
        .free_tx_buffer = wifi_buf_free,
    };
    esp_read_mac(net_cfg.mac_addr, ESP_MAC_WIFI_STA);
    ESP_ERROR_CHECK(tinyusb_net_init(&net_cfg));

    // The station interface has no IP stack (it is a pure bridge); only the setup
    // hotspot needs one.
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_ap();
    wifi_init_config_t wcfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&wcfg));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_start());
    esp_wifi_set_ps(WIFI_PS_NONE);

    if (!auto_connect()) {
        run_portal(false);
    }

    bool was_connected = true;
    while (true) {
        switch (button_get(pdMS_TO_TICKS(250))) {
        case BTN_CLICK:
            app_switch_mode(APP_MODE_SNIFFER);
            break;
        case BTN_LONG:
            run_portal(true);
            was_connected = !s_connected;   // force LED refresh below
            break;
        default:
            break;
        }
        if (s_connected != was_connected) {
            was_connected = s_connected;
            if (s_connected) {
                LED_CONNECTED();
            } else {
                LED_CONNECTING();
            }
        }
    }
}
