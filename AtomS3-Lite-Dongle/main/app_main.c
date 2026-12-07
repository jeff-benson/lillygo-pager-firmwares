// AtomS3-Lite-Dongle: M5Stack AtomS3 Lite as a pocket USB dongle.
//
//   Power on          -> Hunter (Wi-Fi/BLE device finder web app at http://192.168.7.1), LED orange
//   Click the button  -> BLE adapter (USB Bluetooth controller), LED solid blue
//   Click again       -> Wi-Fi adapter (USB Ethernet bridged to Wi-Fi), LED blinking
//   Click again       -> Wi-Fi/BLE sniffer (USB serial stream for Kismet/Wireshark), LED cyan
//   Click again       -> back to Hunter
//
// Unplugging always returns to the Hunter default; the Wi-Fi network is remembered.

#include "board.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "modes.h"
#include "settings.h"

static const char *TAG = "main";

#define NEXT_MODE_MAGIC 0xA70A5300u

// Survives esp_restart() but not a power cycle.
static RTC_NOINIT_ATTR uint32_t s_next_mode_magic;
static RTC_NOINIT_ATTR uint32_t s_next_mode;

void app_switch_mode(app_mode_t mode)
{
    ESP_LOGI(TAG, "switching to mode %d", mode);
    // Quick white flash as feedback, then restart into the new mode.
    led_set(60, 60, 60, 1, 0);
    s_next_mode = mode;
    s_next_mode_magic = NEXT_MODE_MAGIC;
    vTaskDelay(pdMS_TO_TICKS(250));
    esp_restart();
}

static app_mode_t boot_mode(void)
{
    app_mode_t mode = APP_MODE_HUNTER;
    if (esp_reset_reason() == ESP_RST_SW && s_next_mode_magic == NEXT_MODE_MAGIC &&
        (s_next_mode == APP_MODE_BLE || s_next_mode == APP_MODE_WIFI || s_next_mode == APP_MODE_SNIFFER ||
         s_next_mode == APP_MODE_HUNTER)) {
        mode = (app_mode_t)s_next_mode;
    }
    s_next_mode_magic = 0;
    return mode;
}

void app_main(void)
{
    ESP_ERROR_CHECK(settings_init());
    ESP_ERROR_CHECK(board_init());

    switch (boot_mode()) {
    case APP_MODE_WIFI:
        mode_wifi_adapter_run();
        break;
    case APP_MODE_SNIFFER:
        mode_sniffer_run();
        break;
    case APP_MODE_BLE:
        mode_ble_adapter_run();
        break;
    case APP_MODE_HUNTER:
    default:
        mode_hunter_run();
        break;
    }
}
