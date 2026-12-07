// Default mode: USB Bluetooth LE adapter.
//
// The ESP32-S3 Bluetooth controller runs in controller-only mode (no host stack on
// the pager). HCI packets are bridged between the controller's VHCI interface and a
// standard USB Bluetooth class device (E0/01/01), so the computer's own Bluetooth
// stack (BlueZ on Linux, the generic Bluetooth radio driver on Windows) drives it
// exactly like a commercial dongle. Same idea as Zephyr's hci_usb sample.
//
// ESP32-S3 hardware is Bluetooth LE 5 only (no Classic / BR/EDR).

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "board.h"
#include "esp_bt.h"
#include "esp_log.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "modes.h"
#include "tusb.h"
#include "usb_personality.h"

static const char *TAG = "ble_mode";

#define H4_CMD 0x01
#define H4_ACL 0x02
#define H4_EVT 0x04

typedef struct {
    uint16_t len;
    uint8_t data[];
} pkt_t;

static QueueHandle_t s_to_ctrl_q;   // host -> controller (H4-framed)
static QueueHandle_t s_evt_q;       // controller -> host events (no H4 byte)
static QueueHandle_t s_acl_q;       // controller -> host ACL data (no H4 byte)
static SemaphoreHandle_t s_ctrl_ready;
static SemaphoreHandle_t s_evt_done;
static SemaphoreHandle_t s_acl_done;
static bool s_active;

static volatile uint32_t s_n_cmd, s_n_evt, s_n_acl_out, s_n_acl_in;

static pkt_t *pkt_new(uint8_t h4, const void *data, uint16_t len)
{
    size_t total = len + (h4 ? 1 : 0);
    pkt_t *p = malloc(sizeof(pkt_t) + total);
    if (!p) {
        return NULL;
    }
    p->len = (uint16_t)total;
    if (h4) {
        p->data[0] = h4;
        memcpy(p->data + 1, data, len);
    } else {
        memcpy(p->data, data, len);
    }
    return p;
}

// ---------------------------------------------------------------------------
// Controller side (VHCI)
// ---------------------------------------------------------------------------
static void vhci_send_available(void)
{
    xSemaphoreGive(s_ctrl_ready);
}

// Called from the controller task with an H4-framed packet.
static int vhci_host_recv(uint8_t *data, uint16_t len)
{
    if (len < 2) {
        return 0;
    }
    QueueHandle_t q = NULL;
    if (data[0] == H4_EVT) {
        q = s_evt_q;
        s_n_evt++;
    } else if (data[0] == H4_ACL) {
        q = s_acl_q;
        s_n_acl_in++;
    } else {
        return 0;   // SCO/ISO not supported
    }
    pkt_t *p = pkt_new(0, data + 1, len - 1);
    if (p && xQueueSend(q, &p, pdMS_TO_TICKS(100)) != pdTRUE) {
        ESP_LOGW(TAG, "host queue full, dropping packet type %u", data[0]);
        free(p);
    }
    return 0;
}

static const esp_vhci_host_callback_t s_vhci_cb = {
    .notify_host_send_available = vhci_send_available,
    .notify_host_recv = vhci_host_recv,
};

static void to_controller_task(void *arg)
{
    pkt_t *p;
    while (true) {
        xQueueReceive(s_to_ctrl_q, &p, portMAX_DELAY);
        while (!esp_vhci_host_check_send_available()) {
            xSemaphoreTake(s_ctrl_ready, pdMS_TO_TICKS(20));
        }
        esp_vhci_host_send_packet(p->data, p->len);
        free(p);
    }
}

// ---------------------------------------------------------------------------
// USB side (TinyUSB BTH class)
// ---------------------------------------------------------------------------
void tud_bt_hci_cmd_cb(void *hci_cmd, size_t cmd_len)
{
    if (!s_active) {
        return;
    }
    s_n_cmd++;
    pkt_t *p = pkt_new(H4_CMD, hci_cmd, (uint16_t)cmd_len);
    if (p && xQueueSend(s_to_ctrl_q, &p, 0) != pdTRUE) {
        free(p);
    }
}

void tud_bt_acl_data_received_cb(void *acl_data, uint16_t data_len)
{
    if (!s_active) {
        return;
    }
    s_n_acl_out++;
    pkt_t *p = pkt_new(H4_ACL, acl_data, data_len);
    if (p && xQueueSend(s_to_ctrl_q, &p, 0) != pdTRUE) {
        free(p);
    }
}

void tud_bt_event_sent_cb(uint16_t sent_bytes)
{
    if (s_evt_done) {
        xSemaphoreGive(s_evt_done);
    }
}

void tud_bt_acl_data_sent_cb(uint16_t sent_bytes)
{
    if (s_acl_done) {
        xSemaphoreGive(s_acl_done);
    }
}

// One task per IN pipe. Each USB transfer buffer must stay alive until its
// "sent" callback fires, so only one packet per pipe is in flight.
typedef struct {
    QueueHandle_t q;
    SemaphoreHandle_t done;
    bool (*send)(void *, uint16_t);
} pipe_t;

static bool send_evt(void *b, uint16_t l) { return tud_bt_event_send(b, l); }
static bool send_acl(void *b, uint16_t l) { return tud_bt_acl_data_send(b, l); }

static void to_host_task(void *arg)
{
    const pipe_t *pipe = arg;
    pkt_t *p;
    while (true) {
        xQueueReceive(pipe->q, &p, portMAX_DELAY);
        xSemaphoreTake(pipe->done, 0);   // clear any stale completion
        bool sent = tud_mounted() && pipe->send(p->data, p->len);
        if (sent) {
            // Wait for completion; give up if the host goes away mid-transfer.
            while (xSemaphoreTake(pipe->done, pdMS_TO_TICKS(500)) != pdTRUE) {
                if (!tud_mounted()) {
                    break;
                }
            }
        }
        free(p);
    }
}

void mode_ble_adapter_run(void)
{
    s_to_ctrl_q = xQueueCreate(16, sizeof(pkt_t *));
    s_evt_q = xQueueCreate(16, sizeof(pkt_t *));
    s_acl_q = xQueueCreate(16, sizeof(pkt_t *));
    s_ctrl_ready = xSemaphoreCreateBinary();
    s_evt_done = xSemaphoreCreateBinary();
    s_acl_done = xSemaphoreCreateBinary();

    esp_bt_controller_config_t bt_cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_bt_controller_init(&bt_cfg));
    ESP_ERROR_CHECK(esp_bt_controller_enable(ESP_BT_MODE_BLE));
    ESP_ERROR_CHECK(esp_vhci_host_register_callback(&s_vhci_cb));

    static pipe_t evt_pipe, acl_pipe;
    evt_pipe = (pipe_t){ .q = s_evt_q, .done = s_evt_done, .send = send_evt };
    acl_pipe = (pipe_t){ .q = s_acl_q, .done = s_acl_done, .send = send_acl };
    xTaskCreate(to_controller_task, "hci_to_ctrl", 3072, NULL, 6, NULL);
    xTaskCreate(to_host_task, "hci_evt_usb", 3072, &evt_pipe, 6, NULL);
    xTaskCreate(to_host_task, "hci_acl_usb", 3072, &acl_pipe, 6, NULL);

    s_active = true;
    ESP_ERROR_CHECK(usb_personality_start(USB_PERSONALITY_BTH));

    // Solid blue = BLE adapter; brighter once the computer has configured it.
    bool last_mounted = false;
    led_set(0, 0, 30, 1, 0);
    while (true) {
        button_event_t b = button_get(pdMS_TO_TICKS(250));
        if (b == BTN_CLICK) {
            app_switch_mode(APP_MODE_WIFI);
        }
        bool mounted = usb_personality_mounted();
        if (mounted != last_mounted) {
            last_mounted = mounted;
            led_set(0, 0, mounted ? 120 : 30, 1, 0);
        }
    }
}
