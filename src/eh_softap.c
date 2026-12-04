/* Launcher-only setup hotspot.
 *
 * With no saved network, or after a minute without a Hub session, the Launcher opens an open
 * access point "EspHub-XXXX" next to its station. Clients POST the same JSON operations the USB
 * console takes (wifi.scan, wifi.join, wifi.status), plus app.start, to http://192.168.4.1/api; GET / serves a
 * small page that does the same, and DNS answers every name with the AP address so phones
 * show it as a captive portal. While a client is connected and has made a request in the last
 * two minutes, the station makes no background attempts (they would move the AP off its
 * channel); requested joins still run. The AP closes once the Hub
 * session has been up for 30 seconds and no client has made a request for 30 seconds.
 *
 * SPDX-License-Identifier: MIT */
#include <stdio.h>
#include <string.h>
#include <stdatomic.h>
#include <unistd.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_ota_ops.h"
#include "esp_wifi.h"
#include "lwip/sockets.h"
#include "mbedtls/platform_util.h"
#include "cJSON.h"
#include "eh_priv.h"

#define OFFLINE_MS 60000 /* without a Hub session before the AP opens */
#define CLOSE_MS 30000   /* Hub session and client quiet time before it closes */
#define IDLE_MS 120000   /* a connected client without requests stops holding the station */
#define BODY_MAX 512

static const char page[] =
    "<!doctype html><meta charset=utf-8><meta name=viewport content='width=device-width'>"
    "<title>EspHub Wi-Fi</title><style>body{font:16px system-ui;margin:2em auto;max-width:24em;padding:0 1em}"
    "input,select,button{font:inherit;box-sizing:border-box;width:100%;margin:.3em 0;padding:.5em}</style>"
    "<h3>Connect this device to Wi-Fi</h3><select id=s><option>Scanning...</option></select>"
    "<input id=m placeholder='Other network name'><input id=p type=password placeholder=Password>"
    "<button id=b>Connect</button><p id=o></p><button id=r hidden>Restart into the app</button><script>"
    "const api=(b,ms)=>fetch('/api',{method:'POST',body:JSON.stringify(b),signal:AbortSignal.timeout(ms||6000)})"
    ".then(r=>r.json());"
    "api({op:'wifi.scan'},25000).then(r=>{s.length=0;(r.ssids||[]).forEach(x=>s.add(new Option(x,x)))})"
    ".catch(()=>{s.length=0;s.add(new Option('Scan failed; type the name below',''))});"
    "let t,joined='',lost=0;"
    "b.onclick=()=>{const n=m.value||s.value;clearInterval(t);o.textContent='Joining '+n+'...';"
    "api({op:'wifi.join',ssid:n,password:p.value}).then(r=>{if(r.error)return o.textContent=r.error;"
    "joined='';lost=0;t=setInterval(()=>api({op:'wifi.status'}).then(x=>{lost=0;"
    "if(x.hub){o.textContent='Online.';r.hidden=!x.app;return clearInterval(t)}"
    "if(x.state=='failed'){o.textContent='Could not join '+n+'. Check the password.';return clearInterval(t)}"
    "if(x.state=='saved'){joined=x.connected||n;o.textContent='Joined '+joined+'. Connecting to EspHub...'}})"
    ".catch(()=>{o.textContent=joined&&++lost>5?'The device joined '+joined+' and closed its hotspot. "
    "Check the device in EspHub.':'Reconnecting to the device hotspot...'}),2000)})"
    ".catch(()=>o.textContent='The device did not answer. Rejoin its hotspot and try again.')};"
    "r.onclick=()=>api({op:'app.start'}).then(x=>{r.hidden=!x.error;"
    "o.textContent=x.error||'Restarting into the app. You can close this page.'})</script>";

static esp_netif_t *s_netif;
static httpd_handle_t s_http;
static uint32_t s_ip; /* AP address, network order */
static char s_portal[40];
static atomic_int s_clients;
static _Atomic TickType_t s_active; /* last client connect or request */

/* Only the hotspot side may configure Wi-Fi: the server also listens on the station's LAN. */
static bool from_hotspot(httpd_req_t *req)
{
    struct sockaddr_storage local;
    socklen_t len = sizeof(local);
    uint32_t ip = 0;
    if (getsockname(httpd_req_to_sockfd(req), (struct sockaddr *)&local, &len) != 0) return false;
    if (local.ss_family == AF_INET) ip = ((struct sockaddr_in *)&local)->sin_addr.s_addr;
#if CONFIG_LWIP_IPV6
    else if (local.ss_family == AF_INET6 && IN6_IS_ADDR_V4MAPPED(&((struct sockaddr_in6 *)&local)->sin6_addr))
        memcpy(&ip, &((struct sockaddr_in6 *)&local)->sin6_addr.s6_addr[12], 4);
#endif
    return ip && ip == s_ip;
}

static esp_err_t get_page(httpd_req_t *req)
{
    if (!from_hotspot(req)) return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, NULL);
    s_active = xTaskGetTickCount();
    httpd_resp_set_type(req, "text/html");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, page, sizeof(page) - 1);
}

static bool app_installed(void)
{
    const esp_partition_t *app = esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_ANY, "app");
    esp_app_desc_t desc;
    return app && esp_ota_get_partition_description(app, &desc) == ESP_OK;
}

static esp_err_t post_api(httpd_req_t *req)
{
    if (!from_hotspot(req)) return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, NULL);
    s_active = xTaskGetTickCount();
    if (req->content_len >= BODY_MAX) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "request too large");
    char body[BODY_MAX];
    size_t got = 0;
    while (got < req->content_len) {
        int r = httpd_req_recv(req, body + got, req->content_len - got);
        if (r <= 0) {
            mbedtls_platform_zeroize(body, sizeof(body));
            return ESP_FAIL;
        }
        got += r;
    }
    body[got] = '\0';
    cJSON *request = cJSON_Parse(body);
    mbedtls_platform_zeroize(body, sizeof(body));
    cJSON *reply = cJSON_CreateObject();
    const char *op = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(request, "op"));
    if (!cJSON_IsObject(request)) {
        cJSON_AddStringToObject(reply, "error", "expected a JSON object");
    } else if (op && !strcmp(op, "app.start")) {
        /* Same as the USB console's `app`: verify and select the app, then restart into it. */
        if (eh_select_app() == ESP_OK) {
            cJSON_AddBoolToObject(reply, "restarting", true);
            eh_schedule_reboot(1000);
        } else {
            cJSON_AddStringToObject(reply, "error", "no bootable app");
        }
    } else {
        eh_wifi_setup_command(request, reply);
        if (op && !strcmp(op, "wifi.status")) cJSON_AddBoolToObject(reply, "app", app_installed());
    }
    cJSON_Delete(request);
    char *out = cJSON_PrintUnformatted(reply);
    cJSON_Delete(reply);
    httpd_resp_set_type(req, "application/json");
    esp_err_t e = httpd_resp_sendstr(req, out ? out : "{\"error\":\"out of memory\"}");
    cJSON_free(out);
    return e;
}

/* Operating-system captive-portal probes land here and are sent to the page. */
static esp_err_t to_portal(httpd_req_t *req, httpd_err_code_t err)
{
    if (!from_hotspot(req)) return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, NULL);
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", s_portal);
    return httpd_resp_send(req, NULL, 0);
}

/* Answers every query with the AP address. Bound to that address, so the LAN never sees it. */
static void dns_task(void *arg)
{
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons(53), .sin_addr.s_addr = s_ip};
    if (s < 0 || bind(s, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        ESP_LOGW(EH_TAG, "hotspot: DNS unavailable");
        if (s >= 0) close(s);
        vTaskDelete(NULL);
    }
    uint8_t msg[512];
    for (;;) {
        struct sockaddr_in from;
        socklen_t from_len = sizeof(from);
        int n = recvfrom(s, msg, sizeof(msg) - 16, 0, (struct sockaddr *)&from, &from_len);
        if (n < 12 || (msg[2] & 0x80) || msg[4] || msg[5] != 1) continue; /* queries with one question */
        int q = 12;
        while (q < n && msg[q]) q += msg[q] + 1;
        if (q + 5 > n) continue;
        bool a = msg[q + 1] == 0 && msg[q + 2] == 1; /* QTYPE A; others get no answer */
        n = q + 5;                       /* drop EDNS and other additional records */
        msg[2] = 0x84 | (msg[2] & 0x01); /* response, authoritative, keep RD */
        msg[3] = 0x80;                   /* RA, no error */
        msg[6] = 0, msg[7] = a;
        memset(msg + 8, 0, 4);
        if (a) {
            const uint8_t answer[12] = {0xc0, 0x0c, 0, 1, 0, 1, 0, 0, 0, 30, 0, 4};
            memcpy(msg + n, answer, sizeof(answer));
            memcpy(msg + n + sizeof(answer), &s_ip, 4);
            n += sizeof(answer) + 4;
        }
        sendto(s, msg, n, 0, (struct sockaddr *)&from, from_len);
    }
}

static void on_ap(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (id == WIFI_EVENT_AP_STACONNECTED) {
        s_active = xTaskGetTickCount();
        atomic_fetch_add(&s_clients, 1);
    } else if (atomic_fetch_sub(&s_clients, 1) <= 0) {
        atomic_store(&s_clients, 0);
    }
}

static bool open_hotspot(void)
{
    static bool dns;
    if (!s_netif) s_netif = esp_netif_create_default_wifi_ap();
    if (!s_netif) return false;
    if (!s_ip) {
        esp_netif_ip_info_t info;
        if (esp_netif_get_ip_info(s_netif, &info) != ESP_OK || !info.ip.addr) return false;
        s_ip = info.ip.addr;
        snprintf(s_portal, sizeof(s_portal), "http://" IPSTR "/", IP2STR(&info.ip));
    }
    if (!dns) dns = xTaskCreate(dns_task, "eh_dns", 3072, NULL, 3, NULL) == pdPASS;
    wifi_config_t ap = {.ap = {.channel = 1, .max_connection = 4, .authmode = WIFI_AUTH_OPEN}};
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
    ap.ap.ssid_len = snprintf((char *)ap.ap.ssid, sizeof(ap.ap.ssid), "EspHub-%02X%02X", mac[4], mac[5]);
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.stack_size = 6144;
    cfg.max_uri_handlers = 2;
    cfg.lru_purge_enable = true;
    if (eh_wifi_set_ap(true) != ESP_OK || esp_wifi_set_config(WIFI_IF_AP, &ap) != ESP_OK ||
        httpd_start(&s_http, &cfg) != ESP_OK) {
        s_http = NULL;
        eh_wifi_set_ap(false);
        return false;
    }
    const httpd_uri_t uris[] = {
        {.uri = "/", .method = HTTP_GET, .handler = get_page},
        {.uri = "/api", .method = HTTP_POST, .handler = post_api},
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) httpd_register_uri_handler(s_http, &uris[i]);
    httpd_register_err_handler(s_http, HTTPD_404_NOT_FOUND, to_portal);
    ESP_LOGW(EH_TAG, "hotspot: %s open for Wi-Fi setup at %s", (char *)ap.ap.ssid, s_portal);
    return true;
}

static void close_hotspot(void)
{
    httpd_stop(s_http);
    s_http = NULL;
    eh_wifi_set_ap(false);
    atomic_store(&s_clients, 0);
    eh_wifi_hold(false);
    ESP_LOGI(EH_TAG, "hotspot: closed");
}

static void hotspot_task(void *arg)
{
    TickType_t offline_since = xTaskGetTickCount(), online_since = 0;
    bool open = false;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        TickType_t now = xTaskGetTickCount();
        if (eh_connected()) {
            offline_since = now;
            if (!online_since) online_since = now;
            if (open && now - online_since >= pdMS_TO_TICKS(CLOSE_MS) && now - s_active >= pdMS_TO_TICKS(CLOSE_MS)) {
                close_hotspot();
                open = false;
            }
            continue;
        }
        online_since = 0;
        eh_wifi_hold(open && atomic_load(&s_clients) > 0 && now - s_active < pdMS_TO_TICKS(IDLE_MS));
        if (!open && (eh_wifi_count() == 0 || now - offline_since >= pdMS_TO_TICKS(OFFLINE_MS))) {
            open = open_hotspot();
            if (!open) offline_since = now; /* retry after another full minute */
        }
    }
}

void eh_softap_start(void)
{
    static bool started;
    if (started) return;
    esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_AP_STACONNECTED, on_ap, NULL);
    esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_AP_STADISCONNECTED, on_ap, NULL);
    started = xTaskCreate(hotspot_task, "eh_hotspot", 4096, NULL, 2, NULL) == pdPASS;
}
