/* Network callbacks must wake a portMAX_DELAY agent on IP loss, not just gain. */
#include "fake-idf.h"
#include <stdio.h>
#include <stdlib.h>

typedef const char *esp_event_base_t;
typedef struct { int unused; } esp_netif_t;
typedef struct { uint32_t addr; } esp_ip4_addr_t;
typedef struct { esp_ip4_addr_t ip; } esp_netif_ip_info_t;
typedef struct { esp_netif_t *esp_netif; esp_netif_ip_info_t ip_info; } ip_event_got_ip_t;
typedef struct { int rssi, primary; unsigned char ssid[33]; } wifi_ap_record_t;
typedef struct { int reason; } wifi_event_sta_disconnected_t;
typedef struct { int unused; } wifi_init_config_t;
#define IP_EVENT "IP"
#define WIFI_EVENT "WIFI"
#define IP_EVENT_STA_GOT_IP 1
#define IP_EVENT_ETH_GOT_IP 2
#define IP_EVENT_STA_LOST_IP 3
#define IP_EVENT_ETH_LOST_IP 4
#define WIFI_EVENT_STA_STOP 7
#define WIFI_EVENT_STA_START 5
#define WIFI_EVENT_STA_DISCONNECTED 6
#define ESP_EVENT_ANY_ID -1
#define WIFI_STORAGE_RAM 0
#define WIFI_MODE_STA 0
#define WIFI_INIT_CONFIG_DEFAULT() ((wifi_init_config_t){0})
#define IPSTR "%u.%u.%u.%u"
#define IP2STR(ip) 10u, 0u, 0u, (unsigned)((ip)->addr & 0xffu)
#define ESP_RETURN_ON_ERROR(expr, ...) do { esp_err_t e_ = (expr); if (e_ != ESP_OK) return e_; } while (0)
static esp_err_t esp_netif_init(void) { return ESP_OK; }
static esp_err_t esp_event_loop_create_default(void) { return ESP_OK; }
static esp_netif_t *esp_netif_get_handle_from_ifkey(const char *key) { return NULL; }
static esp_err_t esp_netif_get_ip_info(esp_netif_t *netif, esp_netif_ip_info_t *ip) { return ESP_FAIL; }
static bool esp_netif_is_netif_up(esp_netif_t *n) { return false; }
#if !CONFIG_EH_NET_ETHERNET_ONLY
static esp_err_t esp_wifi_sta_get_ap_info(wifi_ap_record_t *ap) { return ESP_FAIL; }
#endif
typedef void (*event_handler_t)(void *, esp_event_base_t, int32_t, void *);
static event_handler_t handlers[7];
static void *handler_args[7];
static esp_err_t esp_event_handler_register(esp_event_base_t base, int32_t id, event_handler_t handler, void *arg)
{ if (id == ESP_EVENT_ANY_ID) id = WIFI_EVENT_STA_DISCONNECTED; assert(id > 0 && id < 7); handlers[id] = handler; handler_args[id] = arg; return ESP_OK; }
#include "src/eh_net.c"

static unsigned wakes, disconnects, got_ips, managed_calls;
void eh_agent_notify(void) { ++wakes; }
void eh_wifi_on_started(void) { }
void eh_wifi_on_disconnected(int reason) { assert(reason == 7); ++disconnects; }
void eh_wifi_on_got_ip(void) { ++got_ips; }
esp_err_t eh_wifi_init(void) { return ESP_OK; }
esp_err_t eh_wifi_set_managed(bool enabled) { assert(enabled); ++managed_calls; return ESP_OK; }
int eh_wifi_count(void) { return 0; }
esp_err_t eh_nvs_get_str(const char *key, char *out, size_t len) { out[0] = 0; return ESP_ERR_NOT_FOUND; }

int main(void)
{
    assert(eh_manage_wifi() == ESP_ERR_INVALID_STATE && !managed_calls); /* before the agent starts */
    assert(eh_net_start() == ESP_OK);
    assert(!managed_calls); /* starting the agent never takes the Wi-Fi driver */
    ip_event_got_ip_t ip = { .ip_info.ip.addr = 42 };
#if CONFIG_EH_NET_ETHERNET_ONLY
    assert(!handlers[IP_EVENT_STA_GOT_IP] && !handlers[IP_EVENT_STA_LOST_IP]);
    assert(!handlers[WIFI_EVENT_STA_DISCONNECTED]);
    assert(eh_manage_wifi() == ESP_ERR_NOT_SUPPORTED && !managed_calls);
    handlers[IP_EVENT_ETH_GOT_IP](handler_args[IP_EVENT_ETH_GOT_IP], IP_EVENT, IP_EVENT_ETH_GOT_IP, &ip);
    assert(eh_net_has_ip() && wakes == 1 && !got_ips);
    char text[64];
    eh_net_describe(text, sizeof(text));
    assert(!strcmp(text, "ethernet ip=10.0.0.42 up"));
    handlers[IP_EVENT_ETH_LOST_IP](handler_args[IP_EVENT_ETH_LOST_IP], IP_EVENT, IP_EVENT_ETH_LOST_IP, NULL);
    assert(!eh_net_has_ip() && wakes == 2);
#else
    wifi_event_sta_disconnected_t lost = { .reason = 7 };
    assert(handlers[IP_EVENT_STA_GOT_IP] && handlers[IP_EVENT_ETH_GOT_IP]);
    assert(handlers[IP_EVENT_STA_LOST_IP] && handlers[IP_EVENT_ETH_LOST_IP]);
    assert(handlers[WIFI_EVENT_STA_DISCONNECTED]);
    handlers[IP_EVENT_STA_GOT_IP](handler_args[IP_EVENT_STA_GOT_IP], IP_EVENT, IP_EVENT_STA_GOT_IP, &ip);
    assert(eh_net_has_ip() && wakes == 1 && got_ips == 1);
    handlers[WIFI_EVENT_STA_DISCONNECTED](handler_args[WIFI_EVENT_STA_DISCONNECTED], WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, &lost);
    assert(!eh_net_has_ip() && wakes == 2 && disconnects == 1);
    handlers[IP_EVENT_STA_GOT_IP](handler_args[IP_EVENT_STA_GOT_IP], IP_EVENT, IP_EVENT_STA_GOT_IP, &ip);
    handlers[IP_EVENT_STA_LOST_IP](handler_args[IP_EVENT_STA_LOST_IP], IP_EVENT, IP_EVENT_STA_LOST_IP, NULL);
    assert(!eh_net_has_ip() && wakes == 4);
    handlers[IP_EVENT_ETH_GOT_IP](handler_args[IP_EVENT_ETH_GOT_IP], IP_EVENT, IP_EVENT_ETH_GOT_IP, &ip);
    assert(eh_net_has_ip() && got_ips == 2); /* Ethernet IP cannot complete a station join. */
    handlers[WIFI_EVENT_STA_DISCONNECTED](NULL, WIFI_EVENT, WIFI_EVENT_STA_STOP, NULL);
    assert(eh_net_has_ip()); /* station teardown leaves Ethernet available to the Agent */
    handlers[IP_EVENT_ETH_LOST_IP](handler_args[IP_EVENT_ETH_LOST_IP], IP_EVENT, IP_EVENT_ETH_LOST_IP, NULL);
    assert(!eh_net_has_ip() && wakes == 7);
    assert(eh_manage_wifi() == ESP_OK && managed_calls == 1); /* opt-in */
#endif
    puts("native network loss wake callbacks: ok");
}
