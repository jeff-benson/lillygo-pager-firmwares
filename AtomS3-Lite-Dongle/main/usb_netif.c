#include "usb_netif.h"

#include <stdlib.h>
#include <string.h>
#include "esp_check.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_netif_defaults.h"
#include "lwip/ip4_addr.h"
#include "tinyusb_net.h"
#include "usb_personality.h"

static const char *TAG = "usb_netif";

static esp_netif_t *s_netif;

// USB -> lwIP. TinyUSB reuses its receive buffer as soon as this returns, so the frame
// is copied; lwIP frees the copy through usb_free_rx() when it is done with it.
static esp_err_t usb_rx(void *buffer, uint16_t len, void *ctx)
{
    if (!s_netif || len == 0) {
        return ESP_OK;
    }
    void *copy = malloc(len);
    if (!copy) {
        return ESP_ERR_NO_MEM;
    }
    memcpy(copy, buffer, len);
    esp_netif_receive(s_netif, copy, len, NULL);
    return ESP_OK;
}

static void usb_free_rx(void *h, void *buffer)
{
    free(buffer);
}

// lwIP -> USB. The buffer belongs to lwIP; send_sync returns once TinyUSB has copied it.
static esp_err_t usb_tx(void *h, void *buffer, size_t len)
{
    if (len > UINT16_MAX) {
        return ESP_FAIL;
    }
    return tinyusb_net_send_sync(buffer, (uint16_t)len, NULL, pdMS_TO_TICKS(100)) == ESP_OK ? ESP_OK : ESP_FAIL;
}

esp_err_t usb_netif_start(int personality)
{
    // The link is "plugged in" from the start: there's nothing upstream to wait for.
    usb_personality_set_net_link(true);
    ESP_RETURN_ON_ERROR(usb_personality_start((usb_personality_t)personality), TAG, "usb");

    // The host's side of the link uses the base MAC; the AtomS3's side uses the
    // (otherwise unused) Ethernet MAC, so the two ends never clash.
    tinyusb_net_config_t net_cfg = { .on_recv_callback = usb_rx };
    esp_read_mac(net_cfg.mac_addr, ESP_MAC_WIFI_STA);
    ESP_RETURN_ON_ERROR(tinyusb_net_init(&net_cfg), TAG, "tinyusb net");

    esp_netif_ip_info_t ip = { 0 };
    ip.ip.addr = ipaddr_addr(USB_NETIF_IP_STR);
    ip.gw.addr = ip.ip.addr;
    ip.netmask.addr = ipaddr_addr("255.255.255.0");

    esp_netif_inherent_config_t base = {
        .flags = (esp_netif_flags_t)(ESP_NETIF_DHCP_SERVER | ESP_NETIF_FLAG_AUTOUP),
        .ip_info = &ip,
        .if_key = "USB_NCM",
        .if_desc = "usb",
        .route_prio = 5,
    };
    esp_netif_config_t cfg = { .base = &base, .stack = ESP_NETIF_NETSTACK_DEFAULT_ETH };
    esp_netif_t *netif = esp_netif_new(&cfg);
    ESP_RETURN_ON_FALSE(netif, ESP_FAIL, TAG, "esp_netif_new");

    esp_netif_driver_ifconfig_t drv = {
        .handle = &s_netif,   // any non-NULL token; the callbacks don't use it
        .transmit = usb_tx,
        .driver_free_rx_buffer = usb_free_rx,
    };
    ESP_RETURN_ON_ERROR(esp_netif_set_driver_config(netif, &drv), TAG, "driver config");

    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_ETH);
    esp_netif_set_mac(netif, mac);

    // No router / DNS in the lease: the phone must keep its own internet connection.
    uint8_t off = 0;
    esp_netif_dhcps_option(netif, ESP_NETIF_OP_SET, ESP_NETIF_ROUTER_SOLICITATION_ADDRESS, &off, sizeof(off));
    esp_netif_dhcps_option(netif, ESP_NETIF_OP_SET, ESP_NETIF_DOMAIN_NAME_SERVER, &off, sizeof(off));

    s_netif = netif;
    esp_netif_action_start(netif, NULL, 0, NULL);
    ESP_LOGI(TAG, "USB network up, AtomS3 at http://" USB_NETIF_IP_STR "/");
    return ESP_OK;
}
