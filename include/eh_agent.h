/*
 * eh_agent - the EspHub SDK, the device side of the Hub protocol.
 *
 * Link this component into an app and call eh_agent_start().
 * Events enter a bounded queue and a low-priority agent task sends them.
 * A full queue drops the event and increments the drop counter.
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#define EH_SDK_VERSION "9.5.2"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Start the agent: Hub connection, status, events, messages and commands. It never
 * touches the Wi-Fi driver. The agent connects over whichever uplink (Wi-Fi station,
 * Ethernet or PPP) obtains an IP address; call eh_manage_wifi() to let the SDK own Wi-Fi.
 * It initializes NVS (never erasing) and esp_netif, and creates the default event loop if
 * it does not exist yet: firmware that calls ESP_ERROR_CHECK(esp_event_loop_create_default())
 * must do so before this call. See docs/porting.md. */
esp_err_t eh_agent_start(void);

/* True while the hub MQTT session is up and our hello has been acknowledged. */
bool eh_connected(void);

/* Best-effort JSON messages. A successful send only hands the payload to the
 * current session's local queue. reply_to is NULL or a received message ID. */
bool eh_message_send(const char *json, const char *reply_to);
/* Non-blocking; returns a heap-owned JSON envelope or NULL. Free after use. */
char *eh_message_receive(void);

/* Reboot into the bootloader and hold it for this boot. Does not return on success. */
esp_err_t eh_enter_bootloader(void);

/* ---- Wi-Fi ------------------------------------------------------------------------- */
/* Let the SDK own the Wi-Fi station: it initializes the driver and connects to the saved
 * networks (visible ones strongest first), reconnecting with backoff. Call it after
 * eh_agent_start() from an application task, before the app initializes Wi-Fi. Idempotent.
 * Returns ESP_ERR_INVALID_STATE if the agent has not started or the app already owns Wi-Fi.
 * With CONFIG_EH_NET_OPENETH=y (QEMU) it starts OpenCores Ethernet instead.
 *
 * Apps that manage Wi-Fi themselves do not call it. They read the saved networks with
 * eh_wifi_list(), and the agent remembers the network the app joins, so the bootloader
 * can reach the Hub for OTA. */
esp_err_t eh_manage_wifi(void);

/* Saved networks, shared with the bootloader. Usable after eh_agent_start(). */
#define EH_WIFI_MAX 5
typedef struct {
    char ssid[33];
    char password[65]; /* empty for an open network */
    bool hidden;
} eh_wifi_config_t;
/* Copies up to max saved networks into out, most recently used first, and returns how
 * many are saved. out may be NULL when max is 0. The copies contain passwords. */
int eh_wifi_list(eh_wifi_config_t *out, int max);
/* Save a network, or update it and move it to the front. password NULL or "" is open.
 * The oldest network is dropped beyond EH_WIFI_MAX. */
esp_err_t eh_wifi_add(const char *ssid, const char *password, bool hidden);
/* Forget a saved network. ESP_ERR_NOT_FOUND if it is not saved. */
esp_err_t eh_wifi_remove(const char *ssid);
/* Apply the device's Wi-Fi transmit power ceiling (8.5 dBm unless the Hub or the `wifi tx_power`
 * command saved another) to a running driver. The SDK does this for its own station; apps that
 * manage Wi-Fi call it after esp_wifi_start(). Harmless while the driver is stopped. */
void eh_wifi_apply_tx_power(void);

/* ---- commands ---------------------------------------------------------------------- */
typedef struct eh_out eh_out_t;
/* argv[0] is the command name. Return 0 for success; non-zero makes the res ok:false with
 * the handler output (or "exit <rc>") as error. Output is capped at CONFIG_EH_CMD_OUT_MAX. */
typedef int (*eh_cmd_handler_t)(int argc, char **argv, eh_out_t *out);
int eh_outf(eh_out_t *out, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
esp_err_t eh_cmd_register(const char *name, const char *help, eh_cmd_handler_t handler);

/* ---- telemetry ----------------------------------------------------------------------- */
/* json: a JSON object text (or NULL for {}). Non-object or invalid JSON is dropped with a warning.
 * Never blocks; dropped (and counted) when the outbound queue is full. */
void eh_event(const char *name, const char *json);

/* ---- reverse HTTP tunnel ------------------------------------------------------------- */
/* Expose a local HTTP port (e.g. esp_http_server on 127.0.0.1:80) through EspHub's
 * owner-only Cloudflare Worker reverse tunnel (https://<device-slug>.esphub.sh).
 *
 * On-demand wake-to-tunnel: while idle no WebSocket/TLS session is held open so sleep
 * is unaffected. All stream buffers and task resources are pre-allocated up front in
 * eh_tunnel_enable(), which fails fast if PSRAM / Kconfig / socket prerequisites are
 * not met. v1 requires PSRAM (CONFIG_SPIRAM=y and CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC=y),
 * CONFIG_LWIP_NETIF_LOOPBACK=y, CONFIG_MBEDTLS_SSL_IN_CONTENT_LEN >= 16384, and
 * CONFIG_LWIP_MAX_SOCKETS >= 6 + 2 * max_streams. */
typedef struct {
    uint16_t local_port;          /* Local TCP/HTTP port on 127.0.0.1 (default 80) */
    uint8_t max_streams;          /* Concurrent stream slots 1..8 (default 3); reported to Hub DO */
    uint32_t stream_rx_buf_bytes; /* Pre-allocated RX ring buffer & flow-control window per stream (default 8192) */
    uint32_t stream_tx_buf_bytes; /* Pre-allocated TX buffer per stream (default 4096) */
    uint32_t idle_timeout_sec;    /* Close idle tunnel WSS after N seconds with 0 streams (default 300) */
} eh_tunnel_config_t;

#define EH_TUNNEL_CONFIG_DEFAULT()         \
    ((eh_tunnel_config_t){                 \
        .local_port = 80,                  \
        .max_streams = 3,                  \
        .stream_rx_buf_bytes = 8192,       \
        .stream_tx_buf_bytes = 4096,       \
        .idle_timeout_sec = 300,           \
    })

esp_err_t eh_tunnel_enable(const eh_tunnel_config_t *cfg);
esp_err_t eh_tunnel_disable(void);
bool eh_tunnel_active(void);

#ifdef __cplusplus
}
#endif
