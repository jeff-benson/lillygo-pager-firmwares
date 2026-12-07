// Persistent settings in NVS (survive reboots and firmware re-flashes from the SD loader).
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

// --- Wi-Fi Router: DNS -------------------------------------------------------
#define DNS_OVERRIDE_MAX 16

typedef struct {
    char name[64];   // "host.example.com" (exact) or "*.example.com" (domain + every subdomain)
    uint32_t ip;     // IPv4, network byte order; 0.0.0.0 = blocked
} dns_override_t;

int settings_dns_load(dns_override_t *out, int max);   // returns the number loaded
void settings_dns_store(const dns_override_t *list, int n);
// Upstream server for everything not overridden; 0 = automatic (the Wi-Fi network's DNS).
uint32_t settings_dns_upstream(void);
void settings_set_dns_upstream(uint32_t ip);
