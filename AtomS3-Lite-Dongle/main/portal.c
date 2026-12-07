#include "portal.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_check.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_wifi.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "lwip/sockets.h"

static const char *TAG = "portal";

#define AP_IP_STR "192.168.4.1"
#define AP_IP_BYTES 192, 168, 4, 1

typedef struct {
    char ssid[33];
    char pass[65];
} submission_t;

static httpd_handle_t s_httpd;
static QueueHandle_t s_sub_q;
static volatile bool s_running;
static char s_status[128];
static char s_ap_name[33];
static TaskHandle_t s_dns_task;

// ---------------------------------------------------------------------------
// Captive DNS: answer every A query with the AP's own address.
// ---------------------------------------------------------------------------
static void dns_task(void *arg)
{
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    struct sockaddr_in addr = { .sin_family = AF_INET, .sin_port = htons(53), .sin_addr.s_addr = htonl(INADDR_ANY) };
    if (sock < 0 || bind(sock, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        ESP_LOGE(TAG, "DNS socket failed");
        if (sock >= 0) {
            close(sock);
        }
        s_dns_task = NULL;
        vTaskDelete(NULL);
        return;
    }
    struct timeval tv = { .tv_sec = 1 };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    uint8_t buf[512];
    while (s_running) {
        struct sockaddr_in from;
        socklen_t from_len = sizeof(from);
        int len = recvfrom(sock, buf, sizeof(buf) - 16, 0, (struct sockaddr *)&from, &from_len);
        if (len < 12) {
            continue;
        }
        uint16_t qdcount = (buf[4] << 8) | buf[5];
        if ((buf[2] & 0x80) || qdcount == 0) {
            continue;   // not a query
        }
        // Skip the first question name.
        int p = 12;
        while (p < len && buf[p] != 0) {
            p += buf[p] + 1;
        }
        p += 5;   // zero byte + QTYPE + QCLASS
        if (p > len) {
            continue;
        }
        uint16_t qtype = (buf[p - 4] << 8) | buf[p - 3];
        // Response header: keep ID, set QR/AA/RA, one question, answer only for A queries.
        buf[2] = 0x84 | (buf[2] & 0x01);   // QR + AA, keep RD
        buf[3] = 0x80;                      // RA, NOERROR
        buf[4] = 0; buf[5] = 1;             // QDCOUNT 1
        buf[6] = 0; buf[7] = (qtype == 1) ? 1 : 0;
        memset(buf + 8, 0, 4);              // NSCOUNT, ARCOUNT
        int out = p;
        if (qtype == 1) {
            const uint8_t ans[] = { 0xC0, 0x0C, 0, 1, 0, 1, 0, 0, 0, 30, 0, 4, AP_IP_BYTES };
            memcpy(buf + out, ans, sizeof(ans));
            out += sizeof(ans);
        }
        sendto(sock, buf, out, 0, (struct sockaddr *)&from, from_len);
    }
    close(sock);
    s_dns_task = NULL;
    vTaskDelete(NULL);
}

// ---------------------------------------------------------------------------
// HTTP
// ---------------------------------------------------------------------------
static void html_escape(char *out, size_t out_len, const char *in)
{
    size_t o = 0;
    for (; *in && o + 7 < out_len; in++) {
        switch (*in) {
        case '<': o += snprintf(out + o, out_len - o, "&lt;"); break;
        case '>': o += snprintf(out + o, out_len - o, "&gt;"); break;
        case '&': o += snprintf(out + o, out_len - o, "&amp;"); break;
        case '"': o += snprintf(out + o, out_len - o, "&quot;"); break;
        default: out[o++] = *in; break;
        }
    }
    out[o] = 0;
}

static void url_decode(char *s)
{
    char *o = s;
    for (; *s; s++) {
        if (*s == '+') {
            *o++ = ' ';
        } else if (*s == '%' && isxdigit((unsigned char)s[1]) && isxdigit((unsigned char)s[2])) {
            char hex[3] = { s[1], s[2], 0 };
            *o++ = (char)strtol(hex, NULL, 16);
            s += 2;
        } else {
            *o++ = *s;
        }
    }
    *o = 0;
}

static const char PAGE_HEAD[] =
    "<!doctype html><html><head><meta charset='utf-8'>"
    "<meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<title>AtomS3 Wi-Fi setup</title><style>"
    "body{font-family:-apple-system,system-ui,sans-serif;margin:0;padding:20px;background:#111;color:#eee}"
    "h1{font-size:1.3em;color:#f80}label{display:block;margin:14px 0 4px}"
    "select,input{width:100%;box-sizing:border-box;padding:12px;font-size:1em;border-radius:8px;border:1px solid #444;background:#222;color:#eee}"
    "button{margin-top:18px;width:100%;padding:14px;font-size:1.1em;border:0;border-radius:8px;background:#f80;color:#000}"
    ".st{padding:10px;border-radius:8px;background:#2a2a2a;margin-bottom:10px}a{color:#f80}"
    "</style></head><body><h1>AtomS3 USB Wi-Fi adapter</h1>";

static esp_err_t root_get(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_sendstr_chunk(req, PAGE_HEAD);

    char line[256], esc[200];
    if (s_status[0]) {
        html_escape(esc, sizeof(esc), s_status);
        snprintf(line, sizeof(line), "<div class='st'>%s</div>", esc);
        httpd_resp_sendstr_chunk(req, line);
    }

    // Scan (takes ~2 s; the phone just waits for the page).
    wifi_scan_config_t sc = { .show_hidden = false };
    uint16_t n = 0;
    wifi_ap_record_t *recs = NULL;
    if (esp_wifi_scan_start(&sc, true) == ESP_OK) {
        esp_wifi_scan_get_ap_num(&n);
        if (n > 30) {
            n = 30;
        }
        recs = calloc(n ? n : 1, sizeof(wifi_ap_record_t));
        if (recs) {
            esp_wifi_scan_get_ap_records(&n, recs);
        } else {
            esp_wifi_clear_ap_list();
            n = 0;
        }
    }

    httpd_resp_sendstr_chunk(req,
        "<form method='post' action='/save'><label>Network</label><select name='ssid'>");
    for (int i = 0; i < n; i++) {
        if (!recs[i].ssid[0]) {
            continue;
        }
        bool dup = false;
        for (int j = 0; j < i; j++) {
            if (strcmp((char *)recs[j].ssid, (char *)recs[i].ssid) == 0) {
                dup = true;
                break;
            }
        }
        if (dup) {
            continue;
        }
        html_escape(esc, sizeof(esc), (char *)recs[i].ssid);
        snprintf(line, sizeof(line), "<option value=\"%s\">%s (%d dBm%s)</option>", esc, esc, recs[i].rssi,
                 recs[i].authmode == WIFI_AUTH_OPEN ? ", open" : "");
        httpd_resp_sendstr_chunk(req, line);
    }
    free(recs);
    httpd_resp_sendstr_chunk(req,
        "</select>"
        "<label>...or type a hidden network name</label><input name='hidden' autocapitalize='off' autocorrect='off'>"
        "<label>Password</label><input name='pass' type='password' autocapitalize='off' autocorrect='off'>"
        "<button type='submit'>Connect</button></form>"
        "<p><a href='/'>Rescan</a></p></body></html>");
    httpd_resp_sendstr_chunk(req, NULL);
    return ESP_OK;
}

// Extracts form field `key` from an urlencoded body.
static void form_field(const char *body, const char *key, char *out, size_t out_len)
{
    out[0] = 0;
    size_t klen = strlen(key);
    const char *p = body;
    while (p && *p) {
        if (strncmp(p, key, klen) == 0 && p[klen] == '=') {
            p += klen + 1;
            const char *end = strchr(p, '&');
            size_t len = end ? (size_t)(end - p) : strlen(p);
            char tmp[200];
            if (len >= sizeof(tmp)) {
                len = sizeof(tmp) - 1;
            }
            memcpy(tmp, p, len);
            tmp[len] = 0;
            url_decode(tmp);
            strlcpy(out, tmp, out_len);
            return;
        }
        p = strchr(p, '&');
        if (p) {
            p++;
        }
    }
}

static esp_err_t save_post(httpd_req_t *req)
{
    char body[512];
    int total = 0;
    while (total < req->content_len && total < (int)sizeof(body) - 1) {
        int r = httpd_req_recv(req, body + total, sizeof(body) - 1 - total);
        if (r <= 0) {
            return ESP_FAIL;
        }
        total += r;
    }
    body[total] = 0;

    submission_t sub;
    char hidden[33];
    form_field(body, "ssid", sub.ssid, sizeof(sub.ssid));
    form_field(body, "hidden", hidden, sizeof(hidden));
    form_field(body, "pass", sub.pass, sizeof(sub.pass));
    if (hidden[0]) {
        strlcpy(sub.ssid, hidden, sizeof(sub.ssid));
    }

    char esc[80], page[700];
    html_escape(esc, sizeof(esc), sub.ssid);
    httpd_resp_set_type(req, "text/html");
    httpd_resp_sendstr_chunk(req, PAGE_HEAD);
    if (!sub.ssid[0]) {
        httpd_resp_sendstr_chunk(req, "<div class='st'>No network chosen.</div><p><a href='/'>Back</a></p></body></html>");
        httpd_resp_sendstr_chunk(req, NULL);
        return ESP_OK;
    }
    snprintf(page, sizeof(page),
             "<div class='st'>Connecting to <b>%s</b>...</div>"
             "<p>Watch the AtomS3 LED:</p><ul>"
             "<li><b>Slow green blink</b>: connected and saved. This hotspot closes; your computer's USB network is live.</li>"
             "<li><b>Slow purple blink</b> again: it failed. Rejoin this hotspot and open <a href='/'>the setup page</a> to see why.</li>"
             "</ul></body></html>",
             esc);
    httpd_resp_sendstr_chunk(req, page);
    httpd_resp_sendstr_chunk(req, NULL);
    xQueueOverwrite(s_sub_q, &sub);
    return ESP_OK;
}

// Everything else (OS connectivity checks, random URLs) is redirected to the setup page,
// which makes phones show their "sign in to network" sheet.
static esp_err_t redirect_any(httpd_req_t *req)
{
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "http://" AP_IP_STR "/");
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}

esp_err_t portal_start(void)
{
    if (s_running) {
        return ESP_OK;
    }
    if (!s_sub_q) {
        s_sub_q = xQueueCreate(1, sizeof(submission_t));
    }
    xQueueReset(s_sub_q);

    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
    snprintf(s_ap_name, sizeof(s_ap_name), "AtomS3-Setup-%02X%02X", mac[4], mac[5]);

    wifi_config_t ap = {0};
    strlcpy((char *)ap.ap.ssid, s_ap_name, sizeof(ap.ap.ssid));
    ap.ap.ssid_len = strlen(s_ap_name);
    ap.ap.authmode = WIFI_AUTH_OPEN;
    ap.ap.max_connection = 2;
    ap.ap.channel = 1;
    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_APSTA), TAG, "apsta");
    ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_AP, &ap), TAG, "ap config");

    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.uri_match_fn = httpd_uri_match_wildcard;
    cfg.stack_size = 8192;
    cfg.lru_purge_enable = true;
    ESP_RETURN_ON_ERROR(httpd_start(&s_httpd, &cfg), TAG, "httpd");
    static const httpd_uri_t root = { .uri = "/", .method = HTTP_GET, .handler = root_get };
    static const httpd_uri_t save = { .uri = "/save", .method = HTTP_POST, .handler = save_post };
    static const httpd_uri_t any = { .uri = "/*", .method = HTTP_GET, .handler = redirect_any };
    httpd_register_uri_handler(s_httpd, &root);
    httpd_register_uri_handler(s_httpd, &save);
    httpd_register_uri_handler(s_httpd, &any);

    s_running = true;
    xTaskCreate(dns_task, "dns", 3072, NULL, 4, &s_dns_task);
    ESP_LOGI(TAG, "setup hotspot %s up at http://" AP_IP_STR "/", s_ap_name);
    return ESP_OK;
}

void portal_stop(void)
{
    if (!s_running) {
        return;
    }
    s_running = false;
    if (s_httpd) {
        httpd_stop(s_httpd);
        s_httpd = NULL;
    }
    for (int i = 0; i < 30 && s_dns_task; i++) {
        vTaskDelay(pdMS_TO_TICKS(100));   // DNS task exits within its 1 s receive timeout
    }
    esp_wifi_set_mode(WIFI_MODE_STA);
    ESP_LOGI(TAG, "setup hotspot closed");
}

bool portal_running(void)
{
    return s_running;
}

bool portal_get_submission(char ssid[33], char pass[65], TickType_t ticks)
{
    submission_t sub;
    if (!s_sub_q || xQueueReceive(s_sub_q, &sub, ticks) != pdTRUE) {
        return false;
    }
    strlcpy(ssid, sub.ssid, 33);
    strlcpy(pass, sub.pass, 65);
    return true;
}

void portal_set_status(const char *msg)
{
    strlcpy(s_status, msg ? msg : "", sizeof(s_status));
}

const char *portal_ap_name(void)
{
    return s_ap_name;
}
