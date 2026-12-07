// Persistent settings in NVS (survive reboots and re-flashes of the same firmware).
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#define WIFI_SAVED_MAX 6

typedef struct {
    char ssid[33];
    char pass[65];
} wifi_cred_t;

esp_err_t settings_init(void);

int settings_get_last_mode(void);
void settings_set_last_mode(int mode);

// Saved Wi-Fi networks, most recently used first. Returns the number loaded.
int settings_wifi_load(wifi_cred_t *out, int max);
// Adds or updates a network and moves it to the front.
void settings_wifi_save(const char *ssid, const char *pass);
void settings_wifi_forget(const char *ssid);
