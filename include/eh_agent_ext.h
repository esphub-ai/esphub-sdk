/*
 * eh_agent extension API - used by the esp-bootloader firmware itself. Apps should not
 * need anything in here.
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"
#include "eh_agent.h"
#include "eh_hub.h"
#include "esp_partition.h"
#include "esp_http_client.h"
#include "cJSON.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Bluetooth MAC address. The Hub uses it to tie the Launcher and app boots of one device together. */
bool eh_ble_address(char out[18]);

/* NVS namespace and keys shared between the Launcher and the SDK. */
#define EH_NVS_NS          "eh"
#define EH_KEY_PENDING     "pending"    /* str: in-progress transfer identity or unacknowledged final event */
#define EH_KEY_LSLOT "lslot" /* Last validated A/B bootloader slot. */
#define EH_KEY_HOLD        "hold"       /* u8: one-shot "stay in bootloader on next boot" (extension) */
#define EH_KEY_WIFIS       "wifis"      /* str: saved Wi-Fi networks, JSON, most recent first */
#define EH_KEY_TOKEN       "tok"        /* str: hub device token eh_dev_... (HTTPS bearer) */
#define EH_KEY_TX_POWER    "txq"        /* u8: Wi-Fi transmit power ceiling, 0.25 dBm (8-84); unset: 8.5 dBm */
#define EH_KEY_TX_TRIAL    "txt"        /* u8: transmit power on trial until the Hub session holds 60 s */

/* Verify the app image and select its partition for the next boot. */
esp_err_t eh_select_app(void);

/* Called by the bootloader download worker, never by the MQTT agent task. */
void eh_pause_mqtt(void);
void eh_resume_mqtt(void);
void eh_install_result_ready(void);

/* Custom op handler. Fill `data` (a cJSON object, owned by the caller) and return ESP_OK,
 * or write a message into err and return an error. Runs on the agent task: must be quick. */
typedef esp_err_t (*eh_op_handler_t)(const cJSON *args, cJSON *data, char *err, size_t errlen);
/* Registers or overrides an op (e.g. the bootloader overrides "install"). */
esp_err_t eh_op_register(const char *op, eh_op_handler_t handler);
/* Returns the active MQTT command_id during an op handler, or "" outside a command. */
const char *eh_current_command_id(void);
/* Optional callback returning a freshly allocated layout JSON object to embed in hello. */
typedef cJSON *(*eh_layout_provider_t)(void);
void eh_set_layout_provider(eh_layout_provider_t fn);


int eh_cmd_run(const char *name, const cJSON *argv, char **out_text);

/* State string reported in hello/status pending_install.state (default "queued"). */
void eh_set_install_state(const char *state);

/* Queue an event; takes ownership of data (may be NULL). Never blocks. */
void eh_event_json(const char *name, cJSON *data);

/* Find the bl partition. */
const esp_partition_t *eh_bootloader_partition(void);

/* Builds https://<host> from the registered plain hostname. */
esp_err_t eh_hub_http_base(char *buf, size_t len);
/* Adds the registered device bearer token to a hub HTTPS request. */
void eh_http_apply_auth(esp_http_client_handle_t client);

/* Graceful reboot from the agent task after `delay_ms` (drains queued events). */
void eh_schedule_reboot(uint32_t delay_ms);

bool eh_net_has_ip(void);

/* ---- Wi-Fi (scan and join need SDK-managed Wi-Fi, see eh_manage_wifi) ---- */
typedef struct {
    char ssid[33];
    int8_t rssi;
    uint8_t channel;
    int auth; /* wifi_auth_mode_t */
    uint8_t bssid[6]; /* strongest AP; connection hint for this scan only */
} eh_ap_t;
int eh_wifi_count(void);
/* Appends {ssid, hidden, open, current} objects (no passwords). */
void eh_wifi_saved_json(cJSON *arr);
/* Blocking scan (~2-3 s), serialised with connection attempts; one entry per SSID, strongest first. */
int eh_wifi_scan(eh_ap_t *out, int max, uint32_t timeout_ms);
/* The connected network, whoever owns the station. */
bool eh_wifi_current(char *ssid, size_t len);
/* Queue a trial on the SDK-managed station; the network is saved only after it obtains
 * an IP address. false if the input is invalid, a trial is active or Wi-Fi is not managed. */
bool eh_wifi_join(const char *ssid, const char *password, bool hidden);
/* "idle", "joining", "saved", "failed", or "unavailable". */
const char *eh_wifi_join_state(void);
bool eh_wifi_join_saved(const char *ssid);
const char *eh_wifi_auth_str(int auth);
void eh_wifi_setup_command(cJSON *request, cJSON *reply);
bool eh_mqtt_connected(void); /* socket up (hello may not be acked yet) */

/* Encode n bytes as 2*n lowercase hex chars plus NUL. */
void eh_hex(const uint8_t *in, size_t n, char *out);

/* NVS helpers (namespace eh). */
esp_err_t eh_nvs_init(void);
esp_err_t eh_nvs_get_str(const char *key, char *buf, size_t len);
char *eh_nvs_get_str_alloc(const char *key); /* malloc'd or NULL */
esp_err_t eh_nvs_set_str(const char *key, const char *val);
uint8_t eh_nvs_get_u8(const char *key, uint8_t def);
esp_err_t eh_nvs_set_u8(const char *key, uint8_t val);
esp_err_t eh_nvs_erase(const char *key);

#ifdef __cplusplus
}
#endif
