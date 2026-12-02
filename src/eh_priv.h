/* SPDX-License-Identifier: MIT */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "sdkconfig.h"
#include "eh_agent.h"
#include "eh_agent_ext.h"

#define EH_TAG "esphub"

/* Launcher diagnostics must not pull in ESP-IDF's error-name table. */
#if CONFIG_EH_LAUNCHER
#define EH_ERR_FMT "0x%x"
#define EH_ERR_ARG(error) ((unsigned)(error))
#else
#define EH_ERR_FMT "%s"
#define EH_ERR_ARG(error) esp_err_to_name(error)
#endif

/* ---- registry (eh_registry.c) ---- */
void eh_registry_builtin_cmds(void);
/* Runs a command; returns malloc'd UTF-8 output via *out_text; rc via return. -1000: unknown */
int eh_cmd_run(const char *name, const cJSON *argv, char **out_text);

/* ---- network (eh_net.c) ---- */
void *eh_malloc_large(size_t size);
/* Observe uplinks and load saved networks; never touches the Wi-Fi driver. */
esp_err_t eh_net_start(void);
esp_err_t eh_wifi_init(void);
/* Hand the station between the SDK (true) and the application (false). */
esp_err_t eh_wifi_set_managed(bool enabled);
bool eh_wifi_managed(void);
/* Agent task: save the network an app-owned station joined, if it is new or changed. */
void eh_wifi_learn(void);
/* Launcher setup hotspot: hold background attempts while a client is connected, and switch the
 * radio between station and AP+station between attempts. */
void eh_wifi_hold(bool hold);
esp_err_t eh_wifi_set_ap(bool on);
void eh_softap_start(void);
void eh_wifi_on_started(void);
void eh_wifi_on_got_ip(void);
void eh_wifi_on_disconnected(int reason);
void eh_net_info(cJSON *obj); /* adds ip, rssi */
int eh_net_describe(char *buf, size_t len);

/* ---- Wi-Fi transmit power ceiling (eh_tx_power.c) ---- */
/* Load the saved ceiling and restore the previous one if a trial was cut short by a restart. */
void eh_tx_power_boot(void);
void eh_tx_power_on_disconnected(void);
/* Agent task: keep or undo a trial whose 60 s have passed. */
void eh_tx_power_service(void);
void eh_tx_power_json(cJSON *obj); /* adds tx_power */
/* `wifi tx_power [<dBm> | default]`, with argv after "tx_power". */
int eh_tx_power_cmd(int argc, char **argv, eh_out_t *out);

/* ---- util (eh_util.c) ---- */
void eh_utf8_sanitize(char *s);
const char *eh_reset_reason_str(void);
const char *eh_ota_state_str(const esp_partition_t *p);
void eh_hex(const uint8_t *in, size_t n, char *out);
cJSON *eh_partitions_json(void);

/* ---- agent (eh_agent.c) ---- */
void eh_agent_notify(void);
/* The agent task owns the console session and its send schedule. */
esp_err_t eh_console_set(bool enabled);
int64_t eh_console_deadline(void);
void eh_console_flush(void);

/* ---- reverse HTTP tunnel (eh_tunnel.c) ---- */
#if CONFIG_EH_LAUNCHER
static inline void eh_tunnel_wake(const char *token, const char *path) { (void)token; (void)path; }
static inline void eh_tunnel_on_network_down(void) {}
static inline void eh_tunnel_hello_json(cJSON *obj) { (void)obj; }
#else
void eh_tunnel_wake(const char *token, const char *path);
void eh_tunnel_on_network_down(void);
void eh_tunnel_hello_json(cJSON *obj);
#endif
esp_err_t eh_hub_host(char *buf, size_t len);

static inline bool eh_is_bootloader(void)
{
#if CONFIG_EH_LAUNCHER
    return true;
#else
    return false;
#endif
}
