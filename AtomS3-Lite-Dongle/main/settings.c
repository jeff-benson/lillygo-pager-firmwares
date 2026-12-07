#include "settings.h"

#include <string.h>
#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"

#define NS "atomdongle"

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
