#pragma once

typedef enum {
    APP_MODE_BLE = 0,
    APP_MODE_WIFI,
    APP_MODE_SNIFFER,
    APP_MODE_HUNTER,     // default at power-on
} app_mode_t;

void mode_ble_adapter_run(void);
void mode_wifi_adapter_run(void);
void mode_sniffer_run(void);
void mode_hunter_run(void);

// Reboots straight into `mode`. USB can't change identity while running, so a mode
// switch is a quick software restart; the computer sees the old device unplug and the
// new one appear.
void app_switch_mode(app_mode_t mode) __attribute__((noreturn));
