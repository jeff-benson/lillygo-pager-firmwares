// Wi-Fi Router mode, network side: the USB link is its own 10.0.0.0/24 network with the
// pager at 10.0.0.1 (gateway, DHCP server and DNS server). Traffic is NATed out through
// the Wi-Fi station. DNS: names in the override list are answered by the pager, all
// others are forwarded to the upstream server (the Wi-Fi network's DNS unless one is set).
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "esp_netif.h"

#define ROUTER_IP_STR "10.0.0.1"

typedef struct {
    uint32_t client_ip;       // last address handed out by DHCP (network order), 0 = none yet
    uint32_t dns_queries;
    uint32_t dns_overridden;
    uint32_t dns_failed;      // upstream unreachable / timed out
    uint32_t upstream;        // upstream DNS in use right now (network order), 0 = none
    bool upstream_manual;
    uint64_t to_host_bytes, from_host_bytes;
} router_stats_t;

// Starts USB (router personality), the 10.0.0.1 network, DHCP, NAT and the DNS server.
// `sta` is the Wi-Fi station netif (the route to the internet). Call after esp_netif_init().
esp_err_t router_start(esp_netif_t *sta);
void router_get_stats(router_stats_t *out);
// Re-reads the overrides / upstream server from settings (after they are edited).
void router_reload_dns(void);
