#include "router.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include "esp_check.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_random.h"
#include "esp_netif_defaults.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/ip4_addr.h"
#include "lwip/sockets.h"
#include "settings.h"
#include "tinyusb_net.h"
#include "usb_personality.h"

static const char *TAG = "router";

static esp_netif_t *s_usb, *s_sta;
static volatile uint32_t s_client_ip;
static volatile uint32_t s_q, s_over, s_fail;
static volatile uint64_t s_to_host, s_from_host;

static SemaphoreHandle_t s_dns_lock;
static dns_override_t s_over_list[DNS_OVERRIDE_MAX];
static int s_over_n;
static uint32_t s_upstream_manual;

// ---------------------------------------------------------------------------
// USB network interface (same plumbing as the AtomS3's Hunter mode)
// ---------------------------------------------------------------------------
// USB -> lwIP. TinyUSB reuses its buffer when this returns, so the frame is copied;
// lwIP frees the copy through usb_free_rx().
static esp_err_t usb_rx(void *buffer, uint16_t len, void *ctx)
{
    if (!s_usb || len == 0) {
        return ESP_OK;
    }
    void *copy = malloc(len);
    if (!copy) {
        return ESP_ERR_NO_MEM;
    }
    memcpy(copy, buffer, len);
    s_from_host += len;
    esp_netif_receive(s_usb, copy, len, NULL);
    return ESP_OK;
}

static void usb_free_rx(void *h, void *buffer)
{
    free(buffer);
}

static esp_err_t usb_tx(void *h, void *buffer, size_t len)
{
    if (len > UINT16_MAX) {
        return ESP_FAIL;
    }
    if (tinyusb_net_send_sync(buffer, (uint16_t)len, NULL, pdMS_TO_TICKS(100)) != ESP_OK) {
        return ESP_FAIL;
    }
    s_to_host += len;
    return ESP_OK;
}

static void on_client_ip(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    ip_event_ap_staipassigned_t *e = data;
    if (e->esp_netif == s_usb) {
        s_client_ip = e->ip.addr;
        ESP_LOGI(TAG, "device got " IPSTR, IP2STR(&e->ip));
    }
}

// ---------------------------------------------------------------------------
// DNS server
// ---------------------------------------------------------------------------
#define DNS_BUF     1500
#define PENDING_MAX 32
#define PENDING_TTL pdMS_TO_TICKS(5000)

typedef struct {
    bool used;
    uint16_t client_id, our_id;
    struct sockaddr_in client;
    TickType_t t;
} pending_t;

static pending_t s_pending[PENDING_MAX];
static uint16_t s_next_id;

void router_reload_dns(void)
{
    dns_override_t list[DNS_OVERRIDE_MAX];
    int n = settings_dns_load(list, DNS_OVERRIDE_MAX);
    for (int i = 0; i < n; i++) {
        for (char *c = list[i].name; *c; c++) {
            *c = (char)tolower((unsigned char)*c);
        }
    }
    uint32_t up = settings_dns_upstream();
    xSemaphoreTake(s_dns_lock, portMAX_DELAY);
    memcpy(s_over_list, list, sizeof(dns_override_t) * n);
    s_over_n = n;
    s_upstream_manual = up;
    xSemaphoreGive(s_dns_lock);
}

static uint32_t upstream_ip(void)
{
    if (s_upstream_manual) {
        return s_upstream_manual;
    }
    esp_netif_dns_info_t dns;
    if (s_sta && esp_netif_get_dns_info(s_sta, ESP_NETIF_DNS_MAIN, &dns) == ESP_OK &&
        dns.ip.type == ESP_IPADDR_TYPE_V4 && dns.ip.u_addr.ip4.addr) {
        return dns.ip.u_addr.ip4.addr;
    }
    return 0;
}

// Reads the question name (lowercase, dotted). Returns the offset just past it, or -1.
static int read_qname(const uint8_t *p, int len, char *out, size_t outlen)
{
    int i = 12;
    size_t o = 0;
    while (i < len) {
        uint8_t l = p[i++];
        if (l == 0) {
            out[o] = 0;
            return i;
        }
        if (l & 0xC0 || i + l > len || o + l + 2 > outlen) {
            return -1;   // compression isn't used in questions; anything else is malformed
        }
        if (o) {
            out[o++] = '.';
        }
        for (int k = 0; k < l; k++) {
            out[o++] = (char)tolower(p[i + k]);
        }
        i += l;
    }
    return -1;
}

// "*.example.com" matches example.com and every name under it; anything else is exact.
static bool name_matches(const char *pattern, const char *name)
{
    if (pattern[0] == '*' && pattern[1] == '.') {
        const char *dom = pattern + 2;
        size_t dl = strlen(dom), nl = strlen(name);
        if (nl == dl) {
            return strcmp(name, dom) == 0;
        }
        return nl > dl && name[nl - dl - 1] == '.' && strcmp(name + nl - dl, dom) == 0;
    }
    return strcmp(pattern, name) == 0;
}

static bool find_override(const char *name, uint32_t *ip)
{
    bool hit = false;
    xSemaphoreTake(s_dns_lock, portMAX_DELAY);
    for (int i = 0; i < s_over_n && !hit; i++) {
        if (name_matches(s_over_list[i].name, name)) {
            *ip = s_over_list[i].ip;
            hit = true;
        }
    }
    xSemaphoreGive(s_dns_lock);
    return hit;
}

// Turns the query in `p` (question ends at `qend`) into a response, in place.
// rcode 0 with ip_answer != NULL adds one A record.
static int make_reply(uint8_t *p, int qend, uint8_t rcode, const uint32_t *ip_answer)
{
    p[2] = 0x80 | 0x04 | (p[2] & 0x01);   // QR, AA, keep RD
    p[3] = 0x80 | rcode;                  // RA
    p[4] = 0; p[5] = 1;                   // QDCOUNT
    p[6] = 0; p[7] = ip_answer ? 1 : 0;   // ANCOUNT
    memset(p + 8, 0, 4);                  // NSCOUNT, ARCOUNT (drops the client's EDNS record)
    int n = qend;
    if (ip_answer) {
        static const uint8_t rr[] = { 0xC0, 0x0C, 0, 1, 0, 1, 0, 0, 0, 60, 0, 4 };   // name ptr, A, IN, TTL 60
        memcpy(p + n, rr, sizeof(rr));
        n += sizeof(rr);
        memcpy(p + n, ip_answer, 4);
        n += 4;
    }
    return n;
}

static void dns_task(void *arg)
{
    int srv = socket(AF_INET, SOCK_DGRAM, 0);
    int up = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(53) };
    a.sin_addr.s_addr = ipaddr_addr(ROUTER_IP_STR);
    if (srv < 0 || up < 0 || bind(srv, (struct sockaddr *)&a, sizeof(a)) != 0) {
        ESP_LOGE(TAG, "DNS server socket failed");
        vTaskDelete(NULL);
    }
    uint8_t *buf = malloc(DNS_BUF);
    s_next_id = (uint16_t)esp_random();
    ESP_LOGI(TAG, "DNS server on " ROUTER_IP_STR ":53");

    while (true) {
        fd_set rd;
        FD_ZERO(&rd);
        FD_SET(srv, &rd);
        FD_SET(up, &rd);
        struct timeval tv = { .tv_sec = 1 };
        int r = select((srv > up ? srv : up) + 1, &rd, NULL, NULL, &tv);

        TickType_t now = xTaskGetTickCount();
        for (int i = 0; i < PENDING_MAX; i++) {
            if (s_pending[i].used && now - s_pending[i].t > PENDING_TTL) {
                s_pending[i].used = false;
                s_fail++;
            }
        }
        if (r <= 0) {
            continue;
        }

        if (FD_ISSET(srv, &rd)) {   // query from the USB device
            struct sockaddr_in from;
            socklen_t fl = sizeof(from);
            int n = recvfrom(srv, buf, DNS_BUF, 0, (struct sockaddr *)&from, &fl);
            if (n >= 12 && !(buf[2] & 0x80)) {
                s_q++;
                char name[256];
                int qend = (buf[4] == 0 && buf[5] == 1) ? read_qname(buf, n, name, sizeof(name)) : -1;
                uint32_t ip;
                if (qend > 0 && qend + 4 <= n && find_override(name, &ip)) {
                    uint16_t qtype = (uint16_t)(buf[qend] << 8 | buf[qend + 1]);
                    qend += 4;
                    s_over++;
                    // A gets the address; every other type (AAAA, HTTPS...) gets "no records"
                    // so the device can't route around the override.
                    int len = make_reply(buf, qend, 0, (qtype == 1 || qtype == 255) ? &ip : NULL);
                    sendto(srv, buf, len, 0, (struct sockaddr *)&from, fl);
                    continue;
                }
                uint32_t upip = upstream_ip();
                int slot = -1;
                for (int i = 0; i < PENDING_MAX && slot < 0; i++) {
                    if (!s_pending[i].used) {
                        slot = i;
                    }
                }
                if (!upip || slot < 0) {
                    s_fail++;
                    if (qend > 0 && qend + 4 <= n) {
                        int len = make_reply(buf, qend + 4, 2, NULL);   // SERVFAIL
                        sendto(srv, buf, len, 0, (struct sockaddr *)&from, fl);
                    }
                    continue;
                }
                pending_t *pd = &s_pending[slot];
                pd->used = true;
                pd->client_id = (uint16_t)(buf[0] << 8 | buf[1]);
                pd->our_id = s_next_id++;
                pd->client = from;
                pd->t = now;
                buf[0] = pd->our_id >> 8;
                buf[1] = pd->our_id & 0xFF;
                struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons(53) };
                to.sin_addr.s_addr = upip;
                sendto(up, buf, n, 0, (struct sockaddr *)&to, sizeof(to));
            }
        }

        if (FD_ISSET(up, &rd)) {   // answer from upstream
            int n = recvfrom(up, buf, DNS_BUF, 0, NULL, NULL);
            if (n >= 12) {
                uint16_t id = (uint16_t)(buf[0] << 8 | buf[1]);
                for (int i = 0; i < PENDING_MAX; i++) {
                    if (s_pending[i].used && s_pending[i].our_id == id) {
                        buf[0] = s_pending[i].client_id >> 8;
                        buf[1] = s_pending[i].client_id & 0xFF;
                        sendto(srv, buf, n, 0, (struct sockaddr *)&s_pending[i].client, sizeof(s_pending[i].client));
                        s_pending[i].used = false;
                        break;
                    }
                }
            }
        }
    }
}

// ---------------------------------------------------------------------------
esp_err_t router_start(esp_netif_t *sta)
{
    s_sta = sta;
    s_dns_lock = xSemaphoreCreateMutex();
    router_reload_dns();

    ESP_RETURN_ON_ERROR(usb_personality_start(USB_PERSONALITY_NCM_ROUTER), TAG, "usb");
    // The device's end of the link gets the station MAC (it never reaches Wi-Fi: the
    // pager routes, it doesn't bridge); the pager's end uses the Ethernet MAC.
    tinyusb_net_config_t net_cfg = { .on_recv_callback = usb_rx };
    esp_read_mac(net_cfg.mac_addr, ESP_MAC_WIFI_STA);
    ESP_RETURN_ON_ERROR(tinyusb_net_init(&net_cfg), TAG, "tinyusb net");

    esp_netif_ip_info_t ip = { 0 };
    ip.ip.addr = ipaddr_addr(ROUTER_IP_STR);
    ip.gw.addr = ip.ip.addr;
    ip.netmask.addr = ipaddr_addr("255.255.255.0");
    esp_netif_inherent_config_t base = {
        .flags = (esp_netif_flags_t)(ESP_NETIF_DHCP_SERVER | ESP_NETIF_FLAG_AUTOUP),
        .ip_info = &ip,
        .if_key = "USB_ROUTER",
        .if_desc = "usb",
        .route_prio = 5,   // below the Wi-Fi station: the internet route stays on Wi-Fi
    };
    esp_netif_config_t cfg = { .base = &base, .stack = ESP_NETIF_NETSTACK_DEFAULT_ETH };
    esp_netif_t *netif = esp_netif_new(&cfg);
    ESP_RETURN_ON_FALSE(netif, ESP_FAIL, TAG, "esp_netif_new");
    esp_netif_driver_ifconfig_t drv = {
        .handle = &s_usb,
        .transmit = usb_tx,
        .driver_free_rx_buffer = usb_free_rx,
    };
    ESP_RETURN_ON_ERROR(esp_netif_set_driver_config(netif, &drv), TAG, "driver config");
    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_ETH);
    esp_netif_set_mac(netif, mac);

    // DHCP lease: gateway 10.0.0.1 (on by default) and DNS 10.0.0.1 (the pager).
    uint8_t offer_dns = 0x02;   // DHCPS_OFFER_DNS
    esp_netif_dhcps_option(netif, ESP_NETIF_OP_SET, ESP_NETIF_DOMAIN_NAME_SERVER, &offer_dns, sizeof(offer_dns));
    esp_netif_dns_info_t dns = { .ip = { .type = ESP_IPADDR_TYPE_V4 } };
    dns.ip.u_addr.ip4.addr = ip.ip.addr;
    esp_netif_set_dns_info(netif, ESP_NETIF_DNS_MAIN, &dns);

    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_AP_STAIPASSIGNED, on_client_ip, NULL));
    s_usb = netif;
    esp_netif_action_start(netif, NULL, 0, NULL);

    esp_netif_set_default_netif(sta);
    esp_err_t err = esp_netif_napt_enable(netif);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "NAT enable failed: %s", esp_err_to_name(err));
        return err;
    }
    xTaskCreate(dns_task, "dns", 4096, NULL, 5, NULL);
    ESP_LOGI(TAG, "router up: " ROUTER_IP_STR "/24, NAT to Wi-Fi");
    return ESP_OK;
}

void router_get_stats(router_stats_t *out)
{
    out->client_ip = s_client_ip;
    out->dns_queries = s_q;
    out->dns_overridden = s_over;
    out->dns_failed = s_fail;
    out->upstream_manual = s_upstream_manual != 0;
    out->upstream = upstream_ip();
    out->to_host_bytes = s_to_host;
    out->from_host_bytes = s_from_host;
}
