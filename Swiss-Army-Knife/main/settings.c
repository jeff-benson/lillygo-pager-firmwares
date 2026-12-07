#include "settings.h"

#include <string.h>
#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"

#define NS "swissknife"

static const char *TAG = "settings";

esp_err_t settings_init(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS partition needs erasing (%s)", esp_err_to_name(err));
        nvs_flash_erase();
        err = nvs_flash_init();
    }
    return err;
}

int settings_get_last_mode(void)
{
    nvs_handle_t h;
    int32_t mode = 0;
    if (nvs_open(NS, NVS_READONLY, &h) == ESP_OK) {
        nvs_get_i32(h, "mode", &mode);
        nvs_close(h);
    }
    return (int)mode;
}

void settings_set_last_mode(int mode)
{
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_i32(h, "mode", mode);
        nvs_commit(h);
        nvs_close(h);
    }
}

static int load_all(wifi_cred_t *list)
{
    nvs_handle_t h;
    size_t size = sizeof(wifi_cred_t) * WIFI_SAVED_MAX;
    memset(list, 0, size);
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) {
        return 0;
    }
    if (nvs_get_blob(h, "wifi", list, &size) != ESP_OK) {
        size = 0;
    }
    nvs_close(h);
    int n = 0;
    while (n < WIFI_SAVED_MAX && list[n].ssid[0]) {
        n++;
    }
    return n;
}

static void store_all(const wifi_cred_t *list)
{
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_blob(h, "wifi", list, sizeof(wifi_cred_t) * WIFI_SAVED_MAX);
        nvs_commit(h);
        nvs_close(h);
    }
}

int settings_wifi_load(wifi_cred_t *out, int max)
{
    wifi_cred_t list[WIFI_SAVED_MAX];
    int n = load_all(list);
    if (n > max) {
        n = max;
    }
    memcpy(out, list, sizeof(wifi_cred_t) * n);
    return n;
}

void settings_wifi_save(const char *ssid, const char *pass)
{
    wifi_cred_t list[WIFI_SAVED_MAX], out[WIFI_SAVED_MAX] = {0};
    int n = load_all(list);
    strlcpy(out[0].ssid, ssid, sizeof(out[0].ssid));
    strlcpy(out[0].pass, pass, sizeof(out[0].pass));
    int o = 1;
    for (int i = 0; i < n && o < WIFI_SAVED_MAX; i++) {
        if (strcmp(list[i].ssid, ssid) != 0) {
            out[o++] = list[i];
        }
    }
    store_all(out);
}

void settings_wifi_forget(const char *ssid)
{
    wifi_cred_t list[WIFI_SAVED_MAX], out[WIFI_SAVED_MAX] = {0};
    int n = load_all(list);
    int o = 0;
    for (int i = 0; i < n; i++) {
        if (strcmp(list[i].ssid, ssid) != 0) {
            out[o++] = list[i];
        }
    }
    store_all(out);
}

int settings_dns_load(dns_override_t *out, int max)
{
    dns_override_t list[DNS_OVERRIDE_MAX];
    size_t size = sizeof(list);
    memset(list, 0, sizeof(list));
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_blob(h, "dns", list, &size) != ESP_OK) {
            memset(list, 0, sizeof(list));
        }
        nvs_close(h);
    }
    int n = 0;
    while (n < DNS_OVERRIDE_MAX && n < max && list[n].name[0]) {
        list[n].name[sizeof(list[n].name) - 1] = 0;
        out[n] = list[n];
        n++;
    }
    return n;
}

void settings_dns_store(const dns_override_t *list, int n)
{
    dns_override_t all[DNS_OVERRIDE_MAX];
    memset(all, 0, sizeof(all));
    if (n > DNS_OVERRIDE_MAX) {
        n = DNS_OVERRIDE_MAX;
    }
    memcpy(all, list, sizeof(dns_override_t) * n);
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_blob(h, "dns", all, sizeof(all));
        nvs_commit(h);
        nvs_close(h);
    }
}

uint32_t settings_dns_upstream(void)
{
    uint32_t ip = 0;
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READONLY, &h) == ESP_OK) {
        nvs_get_u32(h, "dnsup", &ip);
        nvs_close(h);
    }
    return ip;
}

void settings_set_dns_upstream(uint32_t ip)
{
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u32(h, "dnsup", ip);
        nvs_commit(h);
        nvs_close(h);
    }
}
