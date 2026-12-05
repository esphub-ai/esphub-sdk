/*
 * EspHub reverse HTTP tunnel client (on-demand WSS multiplex -> 127.0.0.1:<port>).
 *
 * All stream buffers and framing memory are pre-allocated up front in eh_tunnel_enable()
 * so tunnel traffic never performs dynamic heap allocations or OOMs mid-request.
 * While idle no TLS/WebSocket session is held open, preserving device sleep behavior.
 *
 * SPDX-License-Identifier: MIT
 */
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef EH_TUNNEL_HOST_SIM
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#else
#include "sdkconfig.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_tls.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"
#include "mbedtls/platform.h"
#include "multi_heap.h"
#endif

#include "eh_priv.h"

#define TAG EH_TAG

/* The private TLS pool for boards without PSRAM hooks mbedTLS's allocator, which needs
 * CONFIG_MBEDTLS_CUSTOM_MEM_ALLOC; eh_tunnel_enable() refuses that path without it. Leave the
 * hook out otherwise, because apps that build their own mbedTLS may not declare it. */
#if !defined(EH_TUNNEL_HOST_SIM) && defined(CONFIG_MBEDTLS_CUSTOM_MEM_ALLOC) && CONFIG_MBEDTLS_CUSTOM_MEM_ALLOC
#define EH_TUNNEL_TLS_POOL 1
#else
#define EH_TUNNEL_TLS_POOL 0
#endif

#define EH_TUNNEL_PROTO_VERSION 1
#define EH_TUNNEL_HDR_BYTES 5
#define EH_TUNNEL_MIN_STREAMS 1
#define EH_TUNNEL_MAX_STREAMS 8
#define EH_TUNNEL_MIN_RX_BUF 1024
#define EH_TUNNEL_MAX_RX_BUF 262144
#define EH_TUNNEL_MIN_TX_BUF 1024
#define EH_TUNNEL_MAX_TX_BUF 65536
#define EH_TUNNEL_MIN_IDLE_SEC 5
#define EH_TUNNEL_MAX_IDLE_SEC 3600
#define EH_TUNNEL_MAX_FRAME_PAYLOAD 16384
#define EH_TUNNEL_WS_OVERHEAD_BYTES 64
#define EH_TUNNEL_WS_RX_MIN_BYTES 2048
#define EH_TUNNEL_WS_TX_MIN_BYTES 1024
#define EH_TUNNEL_TX_DATA_OFFSET 13 /* 8B max WS hdr+mask + 5B tunnel hdr */
#define EH_TUNNEL_DEFAULT_TLS_POOL_BYTES 32768U
#define EH_TUNNEL_MIN_TLS_POOL_BYTES 24576U
#define EH_TUNNEL_PEER_INITIAL_CREDIT 65536U
#define EH_TUNNEL_TASK_STACK 6144
#define EH_TUNNEL_SELECT_POLL_MS 100
#define EH_TUNNEL_CONNECT_TIMEOUT_MS 10000
#ifndef EH_TUNNEL_LOCAL_CONNECT_TIMEOUT_MS
#define EH_TUNNEL_LOCAL_CONNECT_TIMEOUT_MS 5000
#endif
#ifndef EH_TUNNEL_PING_INTERVAL_MS
#define EH_TUNNEL_PING_INTERVAL_MS 30000
#endif
#ifndef EH_TUNNEL_PONG_TIMEOUT_MS
#define EH_TUNNEL_PONG_TIMEOUT_MS 10000
#endif

enum {
    FRAME_HELLO = 0x01,
    FRAME_OPEN = 0x02,
    FRAME_OPEN_OK = 0x03,
    FRAME_DATA = 0x04,
    FRAME_WINDOW_UPDATE = 0x05,
    FRAME_END = 0x06,
    FRAME_RST = 0x07,
    FRAME_PING = 0x08,
    FRAME_PONG = 0x09,
};

enum {
    RST_NORMAL = 0,
    RST_CONNECT_FAILED = 1,
    RST_SLOTS_FULL = 2,
    RST_PROTOCOL_ERR = 3,
    RST_TIMEOUT = 4,
    RST_SHUTTING_DOWN = 5,
};

typedef struct {
    uint32_t sid;
    int fd;
    bool active;
    bool connecting;
    int64_t connect_deadline_us;
    bool remote_eof;
    bool shut_wr_sent;
    uint8_t *rx_buf;
    size_t rx_head;
    size_t rx_len;
    uint32_t rx_acked_pending;
    uint32_t peer_credit;
} tunnel_slot_t;

typedef struct {
#ifdef EH_TUNNEL_HOST_SIM
    int fd;
#else
    esp_tls_t *tls;
    int fd;
#endif
    bool connected;
} ws_conn_t;

/* Fixed pre-allocated tunnel state. */
static atomic_bool s_enabled;
static atomic_bool s_stop_requested;
static atomic_bool s_session_abort;
static atomic_bool s_tunnel_active;
static _Atomic uint32_t s_wake_gen;
static _Atomic uint32_t s_active_wake_gen;
static eh_tunnel_config_t s_cfg;
static tunnel_slot_t *s_slots;
static uint8_t *s_slot_slab;
static uint8_t *s_ws_rx_buf;
static uint8_t *s_ws_tx_buf;
static size_t s_ws_rx_buf_bytes;
static size_t s_ws_tx_buf_bytes;
static size_t s_ws_max_rx_payload;
static size_t s_ws_max_tx_payload;
static bool s_using_internal_ram;

/* Wake latch (written by eh_agent task on MQTT wake, read by tunnel task). */
static char s_wake_token[128];
static char s_wake_path[192];
static bool s_wake_pending;

#ifndef EH_TUNNEL_HOST_SIM
static SemaphoreHandle_t s_wake_sem;
static SemaphoreHandle_t s_stopped_sem;
static SemaphoreHandle_t s_lock;
static TaskHandle_t s_task;

/* Private multi_heap pool isolating tunnel_task mbedTLS allocations on no-PSRAM boards. */
static uint8_t *s_tls_pool_raw;
static size_t s_tls_pool_size;
static multi_heap_handle_t s_tls_heap;
static SemaphoreHandle_t s_tls_pool_lock;
#if EH_TUNNEL_TLS_POOL
static bool s_tls_hook_installed;
#endif
static uint32_t s_tls_alloc_cnt;
static uint32_t s_tls_fail_cnt;
static size_t s_tls_max_single;
static size_t s_tls_peak_multi_heap;
static size_t s_tls_handshake_peak_multi_heap;
static size_t s_stack_min_free_bytes;

#if EH_TUNNEL_TLS_POOL
static bool ptr_in_tls_pool(const void *p)
{
    if (!p || !s_tls_pool_raw) return false;
    uintptr_t a = (uintptr_t)p;
    uintptr_t base = (uintptr_t)s_tls_pool_raw;
    return a >= base && a < base + s_tls_pool_size;
}

static void *tunnel_mbedtls_calloc(size_t n, size_t size)
{
    size_t total;
    if (__builtin_mul_overflow(n, size, &total)) return NULL;
    if (s_tls_heap && s_task && xTaskGetCurrentTaskHandle() == s_task) {
        void *p = NULL;
        if (s_tls_pool_lock) xSemaphoreTake(s_tls_pool_lock, portMAX_DELAY);
        if (s_tls_heap) {
            p = multi_heap_malloc(s_tls_heap, total);
            s_tls_alloc_cnt++;
            if (p) {
                if (total > s_tls_max_single) s_tls_max_single = total;
                multi_heap_info_t info;
                multi_heap_get_info(s_tls_heap, &info);
                size_t used = s_tls_pool_size > info.minimum_free_bytes
                                  ? s_tls_pool_size - info.minimum_free_bytes
                                  : 0;
                if (used > s_tls_peak_multi_heap) s_tls_peak_multi_heap = used;
            } else {
                s_tls_fail_cnt++;
            }
        }
        if (s_tls_pool_lock) xSemaphoreGive(s_tls_pool_lock);
        if (p) memset(p, 0, total);
        return p;
    }
    return heap_caps_calloc(n, size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
}

static void tunnel_mbedtls_free(void *ptr)
{
    if (!ptr) return;
    if (ptr_in_tls_pool(ptr)) {
        if (s_tls_pool_lock) xSemaphoreTake(s_tls_pool_lock, portMAX_DELAY);
        if (s_tls_heap) multi_heap_free(s_tls_heap, ptr);
        if (s_tls_pool_lock) xSemaphoreGive(s_tls_pool_lock);
        return;
    }
    free(ptr);
}
#endif

static void log_mem_stage(const char *stage)
{
    size_t g_free = esp_get_free_internal_heap_size();
    size_t g_min = esp_get_minimum_free_heap_size();
    size_t g_largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    size_t pool_cur = 0, pool_min_free = 0, pool_largest = 0;
    if (s_tls_heap && s_tls_pool_lock) {
        xSemaphoreTake(s_tls_pool_lock, portMAX_DELAY);
        if (s_tls_heap) {
            multi_heap_info_t info;
            multi_heap_get_info(s_tls_heap, &info);
            pool_cur = info.total_allocated_bytes;
            pool_min_free = info.minimum_free_bytes;
            pool_largest = info.largest_free_block;
        }
        xSemaphoreGive(s_tls_pool_lock);
    }
    UBaseType_t hwm_words = s_task ? uxTaskGetStackHighWaterMark(s_task) : 0;
    size_t hwm_bytes = (size_t)hwm_words * sizeof(StackType_t);
    if (s_task && (s_stack_min_free_bytes == 0 || hwm_bytes < s_stack_min_free_bytes)) {
        s_stack_min_free_bytes = hwm_bytes;
    }
    ESP_LOGI(TAG,
             "tunnel_mem[%s]: global(free=%zu min=%zu largest=%zu) tls_pool(size=%zu cur=%zu peak=%zu hs_peak=%zu min_free=%zu largest=%zu max1=%zu allocs=%" PRIu32 " fails=%" PRIu32 ") stack_free=%zu",
             stage, g_free, g_min, g_largest, s_tls_pool_size, pool_cur, s_tls_peak_multi_heap,
             s_tls_handshake_peak_multi_heap, pool_min_free, pool_largest, s_tls_max_single,
             s_tls_alloc_cnt, s_tls_fail_cnt, hwm_bytes);
}
#endif

static bool session_aborted(void)
{
    return atomic_load(&s_stop_requested) || atomic_load(&s_session_abort) ||
           atomic_load(&s_wake_gen) != atomic_load(&s_active_wake_gen);
}

static bool valid_token(const char *s)
{
    if (!s || !*s) return false;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (*p <= 0x20 || *p >= 0x7f || *p == '&' || *p == '#') return false;
    }
    return true;
}

static bool valid_path(const char *s)
{
    if (!s || s[0] != '/') return false;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (*p <= 0x20 || *p >= 0x7f || *p == '?' || *p == '#') return false;
    }
    return true;
}

static void be16_put(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)(v & 0xff);
}

static void be32_put(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)((v >> 16) & 0xff);
    p[2] = (uint8_t)((v >> 8) & 0xff);
    p[3] = (uint8_t)(v & 0xff);
}

static uint16_t be16_get(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static uint32_t be32_get(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static size_t base64_encode_small(const uint8_t *in, size_t len, char *out)
{
    static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t i = 0, o = 0;
    while (i + 3 <= len) {
        uint32_t v = ((uint32_t)in[i] << 16) | ((uint32_t)in[i + 1] << 8) | in[i + 2];
        out[o++] = tbl[(v >> 18) & 63];
        out[o++] = tbl[(v >> 12) & 63];
        out[o++] = tbl[(v >> 6) & 63];
        out[o++] = tbl[v & 63];
        i += 3;
    }
    if (i < len) {
        uint32_t v = (uint32_t)in[i] << 16;
        if (i + 1 < len) v |= (uint32_t)in[i + 1] << 8;
        out[o++] = tbl[(v >> 18) & 63];
        out[o++] = tbl[(v >> 12) & 63];
        out[o++] = (i + 1 < len) ? tbl[(v >> 6) & 63] : '=';
        out[o++] = '=';
    }
    out[o] = '\0';
    return o;
}

static int64_t monotonic_us(void)
{
    return esp_timer_get_time();
}

/* ---- transport abstraction (esp-tls on ESP32, plain TCP on host simulation) ---- */

static void ws_transport_close(ws_conn_t *c)
{
#ifdef EH_TUNNEL_HOST_SIM
    if (c->fd >= 0) close(c->fd);
    c->fd = -1;
#else
    if (c->tls) {
        esp_tls_conn_destroy(c->tls);
        c->tls = NULL;
    }
    c->fd = -1;
#endif
    c->connected = false;
}

static bool ws_transport_connect(ws_conn_t *c, const char *host, uint16_t port)
{
    c->fd = -1;
    c->connected = false;
#ifdef EH_TUNNEL_HOST_SIM
    struct addrinfo hints = {0}, *res = NULL;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    char port_str[16];
    snprintf(port_str, sizeof(port_str), "%u", (unsigned)port);
    if (getaddrinfo(host, port_str, &hints, &res) != 0 || !res) return false;
    int fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (fd < 0) {
        freeaddrinfo(res);
        return false;
    }
    if (connect(fd, res->ai_addr, res->ai_addrlen) != 0) {
        close(fd);
        freeaddrinfo(res);
        return false;
    }
    freeaddrinfo(res);
    c->fd = fd;
    c->connected = true;
    return true;
#else
    c->tls = esp_tls_init();
    if (!c->tls) return false;
    esp_tls_cfg_t cfg = {
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = EH_TUNNEL_CONNECT_TIMEOUT_MS,
    };
    if (esp_tls_conn_new_sync(host, (int)strlen(host), (int)port, &cfg, c->tls) != 1) {
        ws_transport_close(c);
        return false;
    }
    int fd = -1;
    if (esp_tls_get_conn_sockfd(c->tls, &fd) != ESP_OK || fd < 0) {
        ws_transport_close(c);
        return false;
    }
    c->fd = fd;
    c->connected = true;
    return true;
#endif
}

static void wait_fd_ready(int fd, bool for_write)
{
    if (fd < 0 || fd >= FD_SETSIZE) return;
    fd_set fds;
    FD_ZERO(&fds);
    FD_SET(fd, &fds);
    struct timeval tv = {.tv_sec = 0, .tv_usec = 50000};
    select(fd + 1, for_write ? NULL : &fds, for_write ? &fds : NULL, NULL, &tv);
}

static ssize_t ws_transport_write_all(ws_conn_t *c, const uint8_t *buf, size_t len)
{
    size_t sent = 0;
    int64_t deadline = monotonic_us() + (int64_t)EH_TUNNEL_CONNECT_TIMEOUT_MS * 1000;
    while (sent < len) {
        if (session_aborted() || monotonic_us() > deadline) {
            c->connected = false;
            return -1;
        }
#ifdef EH_TUNNEL_HOST_SIM
        ssize_t n = send(c->fd, buf + sent, len - sent, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                wait_fd_ready(c->fd, true);
                continue;
            }
            c->connected = false;
            return -1;
        }
        if (n == 0) {
            c->connected = false;
            return -1;
        }
        sent += (size_t)n;
#else
        ssize_t n = esp_tls_conn_write(c->tls, buf + sent, len - sent);
        if (n == ESP_TLS_ERR_SSL_WANT_WRITE) {
            wait_fd_ready(c->fd, true);
            continue;
        }
        if (n == ESP_TLS_ERR_SSL_WANT_READ) {
            wait_fd_ready(c->fd, false);
            continue;
        }
        if (n <= 0) {
            c->connected = false;
            return -1;
        }
        sent += (size_t)n;
#endif
    }
    return (ssize_t)sent;
}

static ssize_t ws_transport_read(ws_conn_t *c, uint8_t *buf, size_t len)
{
#ifdef EH_TUNNEL_HOST_SIM
    ssize_t n = recv(c->fd, buf, len, 0);
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return 0;
    return n == 0 ? -1 : n;
#else
    ssize_t n = esp_tls_conn_read(c->tls, buf, len);
    if (n == ESP_TLS_ERR_SSL_WANT_READ || n == ESP_TLS_ERR_SSL_WANT_WRITE) return 0;
    if (n <= 0) return -1;
    return n;
#endif
}

static bool ws_transport_has_buffered(ws_conn_t *c)
{
#ifdef EH_TUNNEL_HOST_SIM
    (void)c;
    return false;
#else
    return c->tls && esp_tls_get_bytes_avail(c->tls) > 0;
#endif
}

static void ws_set_nonblocking(int fd)
{
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

/* ---- RFC 6455 WebSocket framing (zero heap allocation) ---- */

static bool ws_send_frame(ws_conn_t *c, uint8_t opcode, const uint8_t *payload, size_t len)
{
    if (!c->connected || len > s_ws_max_tx_payload + EH_TUNNEL_HDR_BYTES) return false;
    uint8_t *out = s_ws_tx_buf;
    size_t pos = 0;
    out[pos++] = (uint8_t)(0x80 | (opcode & 0x0f));
    if (len < 126) {
        out[pos++] = (uint8_t)(0x80 | len);
    } else {
        out[pos++] = (uint8_t)(0x80 | 126);
        be16_put(out + pos, (uint16_t)len);
        pos += 2;
    }
    uint8_t mask[4];
    esp_fill_random(mask, sizeof(mask));
    memcpy(out + pos, mask, 4);
    pos += 4;
    for (size_t i = 0; i < len; i++) {
        out[pos + i] = payload[i] ^ mask[i & 3];
    }
    pos += len;
    return ws_transport_write_all(c, out, pos) == (ssize_t)pos;
}

/* Send a tunnel frame whose payload of `len` bytes is ALREADY placed at s_ws_tx_buf + EH_TUNNEL_TX_DATA_OFFSET. */
static bool ws_send_tunnel_inplace(ws_conn_t *c, uint8_t type, uint32_t sid, size_t len)
{
    if (!c->connected || len > s_ws_max_tx_payload) return false;
    size_t total = EH_TUNNEL_HDR_BYTES + len;
    uint8_t *out = s_ws_tx_buf;
    size_t hdr_start;
    if (total < 126) {
        hdr_start = 2;
        out[2] = 0x82; /* FIN=1, opcode=binary */
        out[3] = (uint8_t)(0x80 | total);
    } else {
        hdr_start = 0;
        out[0] = 0x82;
        out[1] = (uint8_t)(0x80 | 126);
        be16_put(out + 2, (uint16_t)total);
    }
    uint8_t mask[4];
    esp_fill_random(mask, sizeof(mask));
    memcpy(out + 4, mask, 4);
    out[8] = type;
    be32_put(out + 9, sid);
    uint8_t *body = out + 8;
    for (size_t i = 0; i < total; i++) {
        body[i] ^= mask[i & 3];
    }
    return ws_transport_write_all(c, out + hdr_start, (8 - hdr_start) + total) ==
           (ssize_t)((8 - hdr_start) + total);
}

static bool ws_send_tunnel(ws_conn_t *c, uint8_t type, uint32_t sid, const uint8_t *payload, size_t len)
{
    if (len > s_ws_max_tx_payload) return false;
    if (len > 0) memcpy(s_ws_tx_buf + EH_TUNNEL_TX_DATA_OFFSET, payload, len);
    return ws_send_tunnel_inplace(c, type, sid, len);
}

static bool ws_send_hello(ws_conn_t *c)
{
    uint8_t payload[10];
    payload[0] = EH_TUNNEL_PROTO_VERSION;
    payload[1] = s_cfg.max_streams;
    be32_put(payload + 2, s_cfg.stream_rx_buf_bytes);
    be16_put(payload + 6, s_cfg.local_port);
    be16_put(payload + 8, (uint16_t)s_cfg.idle_timeout_sec);
    return ws_send_tunnel(c, FRAME_HELLO, 0, payload, sizeof(payload));
}

static bool ws_send_rst(ws_conn_t *c, uint32_t sid, uint8_t reason)
{
    return ws_send_tunnel(c, FRAME_RST, sid, &reason, 1);
}

static bool ws_send_window_update(ws_conn_t *c, uint32_t sid, uint32_t inc)
{
    uint8_t payload[4];
    be32_put(payload, inc);
    return ws_send_tunnel(c, FRAME_WINDOW_UPDATE, sid, payload, sizeof(payload));
}

static bool ws_handshake(ws_conn_t *c, const char *host_header, const char *path, const char *token,
                         size_t *leftover_len)
{
    if (!valid_path(path) || !valid_token(token)) return false;

    uint8_t nonce[16];
    esp_fill_random(nonce, sizeof(nonce));
    char ws_key[32];
    base64_encode_small(nonce, sizeof(nonce), ws_key);

    int req_len = snprintf((char *)s_ws_tx_buf, s_ws_tx_buf_bytes,
                           "GET %s?token=%s HTTP/1.1\r\n"
                           "Host: %s\r\n"
                           "Upgrade: websocket\r\n"
                           "Connection: Upgrade\r\n"
                           "Sec-WebSocket-Key: %s\r\n"
                           "Sec-WebSocket-Version: 13\r\n\r\n",
                           path, token, host_header, ws_key);
    if (req_len <= 0 || (size_t)req_len >= s_ws_tx_buf_bytes) return false;
    if (ws_transport_write_all(c, s_ws_tx_buf, (size_t)req_len) != req_len) return false;

    size_t got = 0;
    const size_t max_hdr = s_ws_rx_buf_bytes < 4096 ? s_ws_rx_buf_bytes : 4096;
    int64_t deadline = monotonic_us() + (int64_t)EH_TUNNEL_CONNECT_TIMEOUT_MS * 1000;
    while (got < max_hdr) {
        if (session_aborted() || monotonic_us() > deadline)
            return false;
        ssize_t n = ws_transport_read(c, s_ws_rx_buf + got, max_hdr - got);
        if (n < 0) return false;
        if (n == 0) {
            wait_fd_ready(c->fd, false);
            continue;
        }
        got += (size_t)n;
        /* Search for \r\n\r\n */
        for (size_t i = 0; i + 4 <= got; i++) {
            if (s_ws_rx_buf[i] == '\r' && s_ws_rx_buf[i + 1] == '\n' &&
                s_ws_rx_buf[i + 2] == '\r' && s_ws_rx_buf[i + 3] == '\n') {
                size_t hdr_end = i + 4;
                if (hdr_end < 12 || memcmp(s_ws_rx_buf, "HTTP/1.1 101", 12) != 0) {
                    int preview = got < 32 ? (int)got : 32;
                    ESP_LOGW(TAG, "tunnel handshake rejected: %.*s", preview, (const char *)s_ws_rx_buf);
                    return false;
                }
                size_t extra = got - hdr_end;
                if (extra > 0) memmove(s_ws_rx_buf, s_ws_rx_buf + hdr_end, extra);
                *leftover_len = extra;
                return true;
            }
        }
    }
    return false;
}

/* ---- stream slot management (fixed pre-allocated pool) ---- */

static void slot_reset(tunnel_slot_t *s)
{
    if (s->fd >= 0) close(s->fd);
    s->fd = -1;
    s->sid = 0;
    s->active = false;
    s->connecting = false;
    s->connect_deadline_us = 0;
    s->remote_eof = false;
    s->shut_wr_sent = false;
    s->rx_head = 0;
    s->rx_len = 0;
    s->rx_acked_pending = 0;
    s->peer_credit = EH_TUNNEL_PEER_INITIAL_CREDIT;
}

static void slots_close_all(void)
{
    if (!s_slots) return;
    for (uint8_t i = 0; i < s_cfg.max_streams; i++) {
        slot_reset(&s_slots[i]);
    }
}

static tunnel_slot_t *slot_find(uint32_t sid)
{
    for (uint8_t i = 0; i < s_cfg.max_streams; i++) {
        if (s_slots[i].active && s_slots[i].sid == sid) return &s_slots[i];
    }
    return NULL;
}

static tunnel_slot_t *slot_alloc(uint32_t sid)
{
    for (uint8_t i = 0; i < s_cfg.max_streams; i++) {
        if (!s_slots[i].active) {
            slot_reset(&s_slots[i]);
            s_slots[i].active = true;
            s_slots[i].sid = sid;
            return &s_slots[i];
        }
    }
    return NULL;
}

static uint8_t slots_active_count(void)
{
    uint8_t n = 0;
    for (uint8_t i = 0; i < s_cfg.max_streams; i++) {
        if (s_slots[i].active) n++;
    }
    return n;
}

static bool slot_rx_push(tunnel_slot_t *s, const uint8_t *data, size_t len)
{
    size_t cap = s_cfg.stream_rx_buf_bytes;
    if (len > cap - s->rx_len) return false;
    size_t tail = (s->rx_head + s->rx_len) % cap;
    size_t first = cap - tail;
    if (first > len) first = len;
    memcpy(s->rx_buf + tail, data, first);
    if (len > first) memcpy(s->rx_buf, data + first, len - first);
    s->rx_len += len;
    return true;
}

/* Returns false only when the WebSocket transport itself fails; a single local
 * stream reset is isolated to its slot so other concurrent streams stay up. */
static bool slot_flush_local(ws_conn_t *c, tunnel_slot_t *s)
{
    size_t cap = s_cfg.stream_rx_buf_bytes;
    while (s->rx_len > 0) {
        size_t chunk = cap - s->rx_head;
        if (chunk > s->rx_len) chunk = s->rx_len;
        ssize_t n = send(s->fd, s->rx_buf + s->rx_head, chunk, 0);
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) break;
            uint32_t sid = s->sid;
            slot_reset(s);
            return ws_send_rst(c, sid, RST_NORMAL);
        }
        if (n == 0) break;
        s->rx_head = (s->rx_head + (size_t)n) % cap;
        s->rx_len -= (size_t)n;
        s->rx_acked_pending += (uint32_t)n;
    }

    uint32_t threshold = s_cfg.stream_rx_buf_bytes / 4;
    if (s->rx_acked_pending > 0 && (s->rx_acked_pending >= threshold || s->rx_len == 0)) {
        uint32_t ack = s->rx_acked_pending;
        s->rx_acked_pending = 0;
        if (!ws_send_window_update(c, s->sid, ack)) return false;
    }

    if (s->remote_eof && s->rx_len == 0 && !s->shut_wr_sent) {
        shutdown(s->fd, SHUT_WR);
        s->shut_wr_sent = true;
    }
    return true;
}

static bool handle_tunnel_frame(ws_conn_t *c, const uint8_t *buf, size_t len,
                                int64_t *last_act, int64_t *last_rx)
{
    if (len < EH_TUNNEL_HDR_BYTES) return false;
    uint8_t type = buf[0];
    uint32_t sid = be32_get(buf + 1);
    const uint8_t *payload = buf + EH_TUNNEL_HDR_BYTES;
    size_t plen = len - EH_TUNNEL_HDR_BYTES;
    int64_t now = monotonic_us();
    *last_rx = now;

    if (type == FRAME_PING) {
        return ws_send_tunnel(c, FRAME_PONG, 0, payload, plen);
    }
    if (type == FRAME_PONG) return true;
    *last_act = now;

    if (type == FRAME_OPEN) {
        if (sid == 0 || slot_find(sid)) return ws_send_rst(c, sid, RST_PROTOCOL_ERR);
        tunnel_slot_t *s = slot_alloc(sid);
        if (!s) return ws_send_rst(c, sid, RST_SLOTS_FULL);

        int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) {
            ESP_LOGW(TAG, "tunnel local socket failed (sid=%" PRIu32 " errno=%d)", sid, errno);
            slot_reset(s);
            return ws_send_rst(c, sid, RST_CONNECT_FAILED);
        }
        ws_set_nonblocking(fd);
        struct sockaddr_in addr = {0};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(s_cfg.local_port);
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        int rc = connect(fd, (struct sockaddr *)&addr, sizeof(addr));
        if (rc == 0) {
            s->fd = fd;
            s->connecting = false;
            s->connect_deadline_us = 0;
            return ws_send_tunnel(c, FRAME_OPEN_OK, sid, NULL, 0);
        }
        if (errno == EINPROGRESS) {
            s->fd = fd;
            s->connecting = true;
            s->connect_deadline_us = now + (int64_t)EH_TUNNEL_LOCAL_CONNECT_TIMEOUT_MS * 1000LL;
            return true;
        }
        ESP_LOGW(TAG, "tunnel local connect failed (sid=%" PRIu32 " port=%u errno=%d)",
                 sid, (unsigned)s_cfg.local_port, errno);
        close(fd);
        slot_reset(s);
        return ws_send_rst(c, sid, RST_CONNECT_FAILED);
    }

    tunnel_slot_t *s = slot_find(sid);
    if (!s) return true;

    if (type == FRAME_DATA) {
        if (!slot_rx_push(s, payload, plen)) {
            uint32_t bad_sid = s->sid;
            slot_reset(s);
            return ws_send_rst(c, bad_sid, RST_PROTOCOL_ERR);
        }
        if (!s->connecting) {
            return slot_flush_local(c, s);
        }
        return true;
    }

    if (type == FRAME_WINDOW_UPDATE) {
        if (plen >= 4) {
            uint32_t inc = be32_get(payload);
            if (UINT32_MAX - s->peer_credit >= inc) s->peer_credit += inc;
            else s->peer_credit = UINT32_MAX;
        }
        return true;
    }

    if (type == FRAME_END) {
        s->remote_eof = true;
        if (!s->connecting) return slot_flush_local(c, s);
        return true;
    }

    if (type == FRAME_RST) {
        slot_reset(s);
        return true;
    }

    return true;
}

/* Parse zero or more complete RFC 6455 frames from s_ws_rx_buf[*frag_len..*rx_len].
 * Fragmented messages are reassembled in-place at s_ws_rx_buf[0..*frag_len), eliminating s_ws_msg_buf. */
static bool ws_drain_frames(ws_conn_t *c, size_t *rx_len, size_t *frag_len, uint8_t *frag_opcode,
                            int64_t *last_act, int64_t *last_rx)
{
    size_t consumed = *frag_len;
    while (*rx_len - consumed >= 2) {
        const uint8_t *p = s_ws_rx_buf + consumed;
        size_t avail = *rx_len - consumed;
        bool fin = (p[0] & 0x80) != 0;
        uint8_t opcode = p[0] & 0x0f;
        bool masked = (p[1] & 0x80) != 0;
        uint64_t plen = p[1] & 0x7f;
        size_t hdr = 2;
        if (plen == 126) {
            if (avail < 4) break;
            plen = be16_get(p + 2);
            hdr = 4;
        } else if (plen == 127) {
            if (avail < 10) break;
            /* Reject > 32-bit frames immediately */
            if (be32_get(p + 2) != 0) return false;
            plen = be32_get(p + 6);
            hdr = 10;
        }
        if (masked) hdr += 4;
        if (plen > s_ws_max_rx_payload + EH_TUNNEL_HDR_BYTES) return false;
        if (avail < hdr + (size_t)plen) break;

        uint8_t *body = s_ws_rx_buf + consumed + hdr;
        if (masked) {
            const uint8_t *mk = p + hdr - 4;
            for (size_t i = 0; i < (size_t)plen; i++) body[i] ^= mk[i & 3];
        }
        consumed += hdr + (size_t)plen;

        if (opcode == 0x08) {
            /* WebSocket CLOSE */
            ws_send_frame(c, 0x08, NULL, 0);
            return false;
        }
        if (opcode == 0x09) {
            /* WebSocket PING -> PONG */
            *last_rx = monotonic_us();
            if (!ws_send_frame(c, 0x0a, body, (size_t)plen)) return false;
            continue;
        }
        if (opcode == 0x0a) {
            *last_rx = monotonic_us();
            continue; /* PONG */
        }

        if (opcode == 0x02 || opcode == 0x00) {
            if (opcode == 0x02) {
                *frag_opcode = 0x02;
                *frag_len = 0;
            } else if (*frag_opcode != 0x02) {
                return false;
            }
            if (fin && *frag_len == 0) {
                if (!handle_tunnel_frame(c, body, (size_t)plen, last_act, last_rx)) return false;
            } else {
                if (*frag_len + (size_t)plen > s_ws_max_rx_payload + EH_TUNNEL_HDR_BYTES) return false;
                memmove(s_ws_rx_buf + *frag_len, body, (size_t)plen);
                *frag_len += (size_t)plen;
                if (fin) {
                    bool ok = handle_tunnel_frame(c, s_ws_rx_buf, *frag_len, last_act, last_rx);
                    *frag_len = 0;
                    *frag_opcode = 0;
                    if (!ok) return false;
                }
            }
        }
    }
    if (consumed > *frag_len) {
        size_t remain = *rx_len - consumed;
        if (remain > 0) memmove(s_ws_rx_buf + *frag_len, s_ws_rx_buf + consumed, remain);
        *rx_len = *frag_len + remain;
    }
    return true;
}

static void run_tunnel_session(const char *host, uint16_t port, const char *host_header,
                               const char *path, const char *token)
{
    if (atomic_load(&s_stop_requested)) return;
#ifdef EH_TUNNEL_HOST_SIM
    atomic_store(&s_active_wake_gen, atomic_load(&s_wake_gen));
#endif
    /* Clear any prior network-down latch before starting a fresh session's handshake. */
    atomic_store(&s_session_abort, false);
    if (session_aborted()) return;

    ws_conn_t conn = {0};
    conn.fd = -1;
#ifndef EH_TUNNEL_HOST_SIM
    log_mem_stage("before_tls");
#endif
    if (!ws_transport_connect(&conn, host, port)) {
        ESP_LOGW(TAG, "tunnel connect failed to %s:%u", host, (unsigned)port);
#ifndef EH_TUNNEL_HOST_SIM
        log_mem_stage("tls_connect_failed");
#endif
        return;
    }
#ifndef EH_TUNNEL_HOST_SIM
    s_tls_handshake_peak_multi_heap = s_tls_peak_multi_heap;
    log_mem_stage("after_tls_handshake");
#endif
    size_t rx_len = 0;
    if (!ws_handshake(&conn, host_header, path, token, &rx_len)) {
        ws_transport_close(&conn);
        return;
    }
    ws_set_nonblocking(conn.fd);
    if (!ws_send_hello(&conn)) {
        ws_transport_close(&conn);
        return;
    }

    atomic_store(&s_tunnel_active, true);
    size_t frag_len = 0;
    uint8_t frag_opcode = 0;
    int64_t last_activity = monotonic_us();
    int64_t last_rx = last_activity;
    int64_t ping_sent = 0;
    bool ping_in_flight = false;
    int64_t idle_limit_us = (int64_t)s_cfg.idle_timeout_sec * 1000000LL;
    int64_t ping_interval_us = (int64_t)EH_TUNNEL_PING_INTERVAL_MS * 1000LL;
    int64_t pong_timeout_us = (int64_t)EH_TUNNEL_PONG_TIMEOUT_MS * 1000LL;

    ESP_LOGI(TAG, "tunnel connected (port=%u max_streams=%u rx_window=%" PRIu32 ")",
             (unsigned)s_cfg.local_port, (unsigned)s_cfg.max_streams, s_cfg.stream_rx_buf_bytes);

    if (rx_len > 0 && !ws_drain_frames(&conn, &rx_len, &frag_len, &frag_opcode, &last_activity, &last_rx)) {
        goto done;
    }

    while (!session_aborted() && eh_net_has_ip()) {
        int64_t now = monotonic_us();
        if (ping_in_flight && last_rx > ping_sent) {
            ping_in_flight = false;
        }
        if (slots_active_count() == 0 && (now - last_activity) >= idle_limit_us) {
            ESP_LOGI(TAG, "tunnel idle timeout (%" PRIu32 "s), closing", s_cfg.idle_timeout_sec);
            ws_send_frame(&conn, 0x08, NULL, 0);
            break;
        }
        if (ping_in_flight) {
            if ((now - ping_sent) >= pong_timeout_us) {
                ESP_LOGW(TAG, "tunnel keepalive timeout, closing");
                break;
            }
        } else if ((now - last_rx) >= ping_interval_us) {
            if (!ws_send_tunnel(&conn, FRAME_PING, 0, NULL, 0)) break;
            ping_in_flight = true;
            ping_sent = now;
        }

        /* Enforce local connect() deadlines so a stalled loopback handshake cannot wedge a slot. */
        bool deadline_ws_broken = false;
        for (uint8_t i = 0; i < s_cfg.max_streams && !deadline_ws_broken; i++) {
            tunnel_slot_t *s = &s_slots[i];
            if (s->active && s->connecting && s->connect_deadline_us > 0 && now >= s->connect_deadline_us) {
                uint32_t sid = s->sid;
                ESP_LOGW(TAG, "tunnel local connect timeout (sid=%" PRIu32 " port=%u)",
                         sid, (unsigned)s_cfg.local_port);
                slot_reset(s);
                if (!ws_send_rst(&conn, sid, RST_TIMEOUT)) deadline_ws_broken = true;
            }
        }
        if (deadline_ws_broken) break;

        /* Drain already-buffered TLS data immediately before sleeping in select(). */
        if (ws_transport_has_buffered(&conn)) {
            ssize_t n = ws_transport_read(&conn, s_ws_rx_buf + rx_len, s_ws_rx_buf_bytes - rx_len);
            if (n < 0) break;
            if (n > 0) {
                rx_len += (size_t)n;
                if (!ws_drain_frames(&conn, &rx_len, &frag_len, &frag_opcode, &last_activity, &last_rx)) break;
            }
            continue;
        }

        fd_set rfds, wfds, efds;
        FD_ZERO(&rfds);
        FD_ZERO(&wfds);
        FD_ZERO(&efds);
        FD_SET(conn.fd, &rfds);
        int maxfd = conn.fd;

        for (uint8_t i = 0; i < s_cfg.max_streams; i++) {
            tunnel_slot_t *s = &s_slots[i];
            if (!s->active || s->fd < 0) continue;
            if (s->connecting) {
                FD_SET(s->fd, &wfds);
                FD_SET(s->fd, &efds);
                if (s->fd > maxfd) maxfd = s->fd;
            } else {
                if (s->peer_credit > 0) {
                    FD_SET(s->fd, &rfds);
                    if (s->fd > maxfd) maxfd = s->fd;
                }
                if (s->rx_len > 0) {
                    FD_SET(s->fd, &wfds);
                    if (s->fd > maxfd) maxfd = s->fd;
                }
            }
        }

        struct timeval tv = {
            .tv_sec = EH_TUNNEL_SELECT_POLL_MS / 1000,
            .tv_usec = (EH_TUNNEL_SELECT_POLL_MS % 1000) * 1000,
        };
        int ready = select(maxfd + 1, &rfds, &wfds, &efds, &tv);
        if (ready < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (ready == 0) continue;

        /* 1. Handle inbound WebSocket bytes from Hub DO. Re-enter loop if any frames
         * were drained so step 2 never inspects stale fd_set bits for recycled local fds. */
        if (FD_ISSET(conn.fd, &rfds)) {
            ssize_t n = ws_transport_read(&conn, s_ws_rx_buf + rx_len, s_ws_rx_buf_bytes - rx_len);
            if (n < 0) break;
            if (n > 0) {
                rx_len += (size_t)n;
                if (!ws_drain_frames(&conn, &rx_len, &frag_len, &frag_opcode, &last_activity, &last_rx)) break;
                continue;
            }
        }

        /* 2. Handle local 127.0.0.1 sockets. */
        bool ws_broken = false;
        for (uint8_t i = 0; i < s_cfg.max_streams && !ws_broken; i++) {
            tunnel_slot_t *s = &s_slots[i];
            if (!s->active || s->fd < 0) continue;

            if (s->connecting && (FD_ISSET(s->fd, &wfds) || FD_ISSET(s->fd, &efds))) {
                int so_err = 0;
                socklen_t slen = sizeof(so_err);
                if (getsockopt(s->fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) != 0 || so_err != 0) {
                    uint32_t sid = s->sid;
                    ESP_LOGW(TAG, "tunnel local connect error (sid=%" PRIu32 " port=%u so_err=%d)",
                             sid, (unsigned)s_cfg.local_port, so_err);
                    slot_reset(s);
                    if (!ws_send_rst(&conn, sid, RST_CONNECT_FAILED)) ws_broken = true;
                    continue;
                }
                s->connecting = false;
                s->connect_deadline_us = 0;
                if (!ws_send_tunnel(&conn, FRAME_OPEN_OK, s->sid, NULL, 0)) {
                    ws_broken = true;
                    continue;
                }
                if (!slot_flush_local(&conn, s)) {
                    ws_broken = true;
                }
                continue;
            }

            if (s->active && s->fd >= 0 && !s->connecting && FD_ISSET(s->fd, &wfds)) {
                last_activity = monotonic_us();
                if (!slot_flush_local(&conn, s)) {
                    ws_broken = true;
                    continue;
                }
            }

            if (s->active && s->fd >= 0 && !s->connecting && s->peer_credit > 0 && FD_ISSET(s->fd, &rfds)) {
                size_t want = s_ws_max_tx_payload;
                if (want > s->peer_credit) want = s->peer_credit;
                ssize_t n = recv(s->fd, s_ws_tx_buf + EH_TUNNEL_TX_DATA_OFFSET, want, 0);
                if (n > 0) {
                    last_activity = monotonic_us();
                    s->peer_credit -= (uint32_t)n;
                    if (!ws_send_tunnel_inplace(&conn, FRAME_DATA, s->sid, (size_t)n)) {
                        ws_broken = true;
                    }
                } else if (n == 0) {
                    last_activity = monotonic_us();
                    uint32_t sid = s->sid;
                    slot_reset(s);
                    if (!ws_send_tunnel(&conn, FRAME_END, sid, NULL, 0)) ws_broken = true;
                } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                    uint32_t sid = s->sid;
                    slot_reset(s);
                    if (!ws_send_rst(&conn, sid, RST_NORMAL)) ws_broken = true;
                }
            }
        }
        if (ws_broken) break;
    }

done:
    slots_close_all();
    ws_transport_close(&conn);
    atomic_store(&s_tunnel_active, false);
    ESP_LOGI(TAG, "tunnel disconnected");
#ifndef EH_TUNNEL_HOST_SIM
    log_mem_stage("after_disconnect");
#endif
}

#ifndef EH_TUNNEL_HOST_SIM
static void tunnel_task(void *arg)
{
    (void)arg;
    for (;;) {
        /* Sleep indefinitely with zero polling so device power / sleep is unaffected. */
        xSemaphoreTake(s_wake_sem, portMAX_DELAY);
        if (atomic_load(&s_stop_requested)) break;

        char tok[sizeof(s_wake_token)] = "";
        char path[sizeof(s_wake_path)] = "";
        bool have = false;
        if (xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE) {
            if (s_wake_pending) {
                strlcpy(tok, s_wake_token, sizeof(tok));
                strlcpy(path, s_wake_path, sizeof(path));
                s_wake_pending = false;
                atomic_store(&s_active_wake_gen, atomic_load(&s_wake_gen));
                have = valid_token(tok) && valid_path(path);
            }
            xSemaphoreGive(s_lock);
        }
        if (!have || !eh_net_has_ip()) continue;

        char hub[EH_HUB_HOST_MAX + 1] = "";
        if (eh_hub_host(hub, sizeof(hub)) != ESP_OK) continue;
        run_tunnel_session(hub, 443, hub, path, tok);
    }
    s_task = NULL;
    xSemaphoreGive(s_stopped_sem);
    vTaskDelete(NULL);
}
#endif

static void free_preallocated(void)
{
    free(s_slots);
    s_slots = NULL;
    free(s_slot_slab);
    s_slot_slab = NULL;
    free(s_ws_rx_buf);
    s_ws_rx_buf = NULL;
    free(s_ws_tx_buf);
    s_ws_tx_buf = NULL;
    s_ws_rx_buf_bytes = 0;
    s_ws_tx_buf_bytes = 0;
    s_ws_max_rx_payload = 0;
    s_ws_max_tx_payload = 0;
#ifndef EH_TUNNEL_HOST_SIM
    if (s_tls_pool_lock) xSemaphoreTake(s_tls_pool_lock, portMAX_DELAY);
    s_tls_heap = NULL;
    free(s_tls_pool_raw);
    s_tls_pool_raw = NULL;
    s_tls_pool_size = 0;
    if (s_tls_pool_lock) xSemaphoreGive(s_tls_pool_lock);
#endif
    s_using_internal_ram = false;
}

static esp_err_t validate_prerequisites(const eh_tunnel_config_t *cfg, bool *use_internal)
{
    if (cfg->local_port == 0) return ESP_ERR_INVALID_ARG;
    if (cfg->max_streams < EH_TUNNEL_MIN_STREAMS || cfg->max_streams > EH_TUNNEL_MAX_STREAMS)
        return ESP_ERR_INVALID_ARG;
    if (cfg->stream_rx_buf_bytes < EH_TUNNEL_MIN_RX_BUF || cfg->stream_rx_buf_bytes > EH_TUNNEL_MAX_RX_BUF)
        return ESP_ERR_INVALID_ARG;
    if (cfg->stream_tx_buf_bytes < EH_TUNNEL_MIN_TX_BUF || cfg->stream_tx_buf_bytes > EH_TUNNEL_MAX_TX_BUF)
        return ESP_ERR_INVALID_ARG;
    if (cfg->idle_timeout_sec < EH_TUNNEL_MIN_IDLE_SEC || cfg->idle_timeout_sec > EH_TUNNEL_MAX_IDLE_SEC)
        return ESP_ERR_INVALID_ARG;

#if !defined(CONFIG_LWIP_NETIF_LOOPBACK) || !CONFIG_LWIP_NETIF_LOOPBACK
    ESP_LOGE(TAG, "eh_tunnel requires CONFIG_LWIP_NETIF_LOOPBACK=y");
    return ESP_ERR_NOT_SUPPORTED;
#elif defined(CONFIG_MBEDTLS_SSL_IN_CONTENT_LEN) && CONFIG_MBEDTLS_SSL_IN_CONTENT_LEN < 16384
    ESP_LOGE(TAG, "eh_tunnel requires CONFIG_MBEDTLS_SSL_IN_CONTENT_LEN >= 16384");
    return ESP_ERR_NOT_SUPPORTED;
#else
#if defined(CONFIG_LWIP_MAX_SOCKETS)
    int required_sockets = 6 + 2 * (int)cfg->max_streams;
    if (CONFIG_LWIP_MAX_SOCKETS < required_sockets) {
        ESP_LOGE(TAG, "eh_tunnel needs CONFIG_LWIP_MAX_SOCKETS >= %d for max_streams=%u (currently %d)",
                 required_sockets, (unsigned)cfg->max_streams, CONFIG_LWIP_MAX_SOCKETS);
        return ESP_ERR_NOT_SUPPORTED;
    }
#endif

    bool have_psram = false;
#if defined(CONFIG_SPIRAM) && CONFIG_SPIRAM
    have_psram = heap_caps_get_total_size(MALLOC_CAP_SPIRAM) > 0;
#endif

    if (have_psram) {
#if !defined(CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC) || !CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC
        ESP_LOGE(TAG, "eh_tunnel with PSRAM requires CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC=y");
        return ESP_ERR_NOT_SUPPORTED;
#endif
#if !defined(CONFIG_MBEDTLS_DYNAMIC_BUFFER) || !CONFIG_MBEDTLS_DYNAMIC_BUFFER
        ESP_LOGW(TAG, "CONFIG_MBEDTLS_DYNAMIC_BUFFER=y is recommended with eh_tunnel");
#endif
        *use_internal = false;
        return ESP_OK;
    }

    /* No PSRAM path: require isolated custom mbedTLS pool + dynamic TLS buffers. */
#if !defined(CONFIG_MBEDTLS_CUSTOM_MEM_ALLOC) || !CONFIG_MBEDTLS_CUSTOM_MEM_ALLOC
    ESP_LOGE(TAG, "eh_tunnel without PSRAM requires CONFIG_MBEDTLS_CUSTOM_MEM_ALLOC=y");
    return ESP_ERR_NOT_SUPPORTED;
#elif !defined(CONFIG_MBEDTLS_DYNAMIC_BUFFER) || !CONFIG_MBEDTLS_DYNAMIC_BUFFER
    ESP_LOGE(TAG, "eh_tunnel without PSRAM requires CONFIG_MBEDTLS_DYNAMIC_BUFFER=y");
    return ESP_ERR_NOT_SUPPORTED;
#else
    if (cfg->tls_pool_bytes != 0 && cfg->tls_pool_bytes < EH_TUNNEL_MIN_TLS_POOL_BYTES) {
        return ESP_ERR_INVALID_ARG;
    }
    *use_internal = true;
    return ESP_OK;
#endif
#endif
}

esp_err_t eh_tunnel_enable(const eh_tunnel_config_t *user_cfg)
{
    if (atomic_load(&s_enabled)) return ESP_ERR_INVALID_STATE;

    eh_tunnel_config_t cfg = user_cfg ? *user_cfg : EH_TUNNEL_CONFIG_DEFAULT();

    bool use_internal = false;
    esp_err_t check = validate_prerequisites(&cfg, &use_internal);
    if (check != ESP_OK) return check;

    const uint32_t caps = (use_internal ? MALLOC_CAP_INTERNAL : MALLOC_CAP_SPIRAM) | MALLOC_CAP_8BIT;
    size_t max_rx_payload = cfg.stream_rx_buf_bytes < EH_TUNNEL_MAX_FRAME_PAYLOAD
                                ? cfg.stream_rx_buf_bytes
                                : EH_TUNNEL_MAX_FRAME_PAYLOAD;
    size_t max_tx_payload = cfg.stream_tx_buf_bytes < EH_TUNNEL_MAX_FRAME_PAYLOAD
                                ? cfg.stream_tx_buf_bytes
                                : EH_TUNNEL_MAX_FRAME_PAYLOAD;
    size_t ws_rx_bytes = max_rx_payload + EH_TUNNEL_HDR_BYTES + EH_TUNNEL_WS_OVERHEAD_BYTES;
    if (ws_rx_bytes < EH_TUNNEL_WS_RX_MIN_BYTES) ws_rx_bytes = EH_TUNNEL_WS_RX_MIN_BYTES;
    size_t ws_tx_bytes = max_tx_payload + EH_TUNNEL_HDR_BYTES + EH_TUNNEL_WS_OVERHEAD_BYTES;
    if (ws_tx_bytes < EH_TUNNEL_WS_TX_MIN_BYTES) ws_tx_bytes = EH_TUNNEL_WS_TX_MIN_BYTES;

    size_t slab_bytes = (size_t)cfg.max_streams * (size_t)cfg.stream_rx_buf_bytes;

    s_slots = heap_caps_calloc(cfg.max_streams, sizeof(tunnel_slot_t), caps);
    s_slot_slab = heap_caps_malloc(slab_bytes, caps);
    s_ws_rx_buf = heap_caps_malloc(ws_rx_bytes, caps);
    s_ws_tx_buf = heap_caps_malloc(ws_tx_bytes, caps);

    if (!s_slots || !s_slot_slab || !s_ws_rx_buf || !s_ws_tx_buf) {
        ESP_LOGE(TAG, "eh_tunnel pre-allocation failed (requested %zu bytes in %s)",
                 slab_bytes + ws_rx_bytes + ws_tx_bytes, use_internal ? "SRAM" : "PSRAM");
        free_preallocated();
        return ESP_ERR_NO_MEM;
    }

#ifndef EH_TUNNEL_HOST_SIM
    size_t pool_bytes = 0;
    if (use_internal) {
        pool_bytes = cfg.tls_pool_bytes ? cfg.tls_pool_bytes : EH_TUNNEL_DEFAULT_TLS_POOL_BYTES;
        if (!s_tls_pool_lock) s_tls_pool_lock = xSemaphoreCreateMutex();
        s_tls_pool_raw = heap_caps_malloc(pool_bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (!s_tls_pool_lock || !s_tls_pool_raw) {
            ESP_LOGE(TAG, "eh_tunnel failed to reserve %zuB private TLS pool in SRAM", pool_bytes);
            free_preallocated();
            return ESP_ERR_NO_MEM;
        }
        s_tls_pool_size = pool_bytes;
        s_tls_alloc_cnt = 0;
        s_tls_fail_cnt = 0;
        s_tls_max_single = 0;
        s_tls_peak_multi_heap = 0;
        s_tls_handshake_peak_multi_heap = 0;
        s_stack_min_free_bytes = 0;
        s_tls_heap = multi_heap_register(s_tls_pool_raw, pool_bytes);
        if (!s_tls_heap) {
            free_preallocated();
            return ESP_ERR_NO_MEM;
        }
#if EH_TUNNEL_TLS_POOL
        if (!s_tls_hook_installed) {
            mbedtls_platform_set_calloc_free(tunnel_mbedtls_calloc, tunnel_mbedtls_free);
            s_tls_hook_installed = true;
        }
#endif
    }
#endif

    for (uint8_t i = 0; i < cfg.max_streams; i++) {
        s_slots[i].fd = -1;
        s_slots[i].rx_buf = s_slot_slab + (size_t)i * (size_t)cfg.stream_rx_buf_bytes;
    }

    s_cfg = cfg;
    s_ws_rx_buf_bytes = ws_rx_bytes;
    s_ws_tx_buf_bytes = ws_tx_bytes;
    s_ws_max_rx_payload = max_rx_payload;
    s_ws_max_tx_payload = max_tx_payload;
    s_using_internal_ram = use_internal;
    atomic_store(&s_stop_requested, false);
    atomic_store(&s_session_abort, false);
    atomic_store(&s_wake_gen, 0);
    atomic_store(&s_active_wake_gen, 0);
    s_wake_pending = false;

#ifndef EH_TUNNEL_HOST_SIM
    if (!s_wake_sem) s_wake_sem = xSemaphoreCreateBinary();
    if (!s_stopped_sem) s_stopped_sem = xSemaphoreCreateBinary();
    if (!s_lock) s_lock = xSemaphoreCreateMutex();
    if (!s_wake_sem || !s_stopped_sem || !s_lock) {
        free_preallocated();
        return ESP_ERR_NO_MEM;
    }
    xSemaphoreTake(s_stopped_sem, 0);
    if (xTaskCreate(tunnel_task, "eh_tunnel", EH_TUNNEL_TASK_STACK, NULL, CONFIG_EH_TASK_PRIO, &s_task) != pdPASS) {
        free_preallocated();
        return ESP_ERR_NO_MEM;
    }
    log_mem_stage("after_enable");
#endif

    atomic_store(&s_enabled, true);
    ESP_LOGI(TAG, "eh_tunnel enabled (%s): port=%u max_streams=%u buf=%zuB tls_pool=%zuB",
             use_internal ? "SRAM" : "PSRAM", (unsigned)s_cfg.local_port, (unsigned)s_cfg.max_streams,
             slab_bytes + ws_rx_bytes + ws_tx_bytes,
#ifndef EH_TUNNEL_HOST_SIM
             s_tls_pool_size
#else
             (size_t)0
#endif
    );
    return ESP_OK;
}

esp_err_t eh_tunnel_disable(void)
{
    if (!atomic_exchange(&s_enabled, false)) return ESP_OK;
    atomic_store(&s_stop_requested, true);
    atomic_store(&s_session_abort, true);
#ifndef EH_TUNNEL_HOST_SIM
    if (s_wake_sem) xSemaphoreGive(s_wake_sem);
    /* Wait for tunnel_task to exit completely before freeing shared buffers. */
    if (s_stopped_sem) xSemaphoreTake(s_stopped_sem, portMAX_DELAY);
#endif
    slots_close_all();
    free_preallocated();
    return ESP_OK;
}

bool eh_tunnel_active(void)
{
    return atomic_load(&s_tunnel_active);
}

void eh_tunnel_debug_stats(char *buf, size_t len)
{
    if (!buf || len == 0) return;
#ifndef EH_TUNNEL_HOST_SIM
    size_t g_free = esp_get_free_internal_heap_size();
    size_t g_min = esp_get_minimum_free_heap_size();
    size_t g_largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    size_t pool_cur = 0, pool_min_free = 0, pool_largest = 0;
    if (s_tls_heap && s_tls_pool_lock) {
        xSemaphoreTake(s_tls_pool_lock, portMAX_DELAY);
        if (s_tls_heap) {
            multi_heap_info_t info;
            multi_heap_get_info(s_tls_heap, &info);
            pool_cur = info.total_allocated_bytes;
            pool_min_free = info.minimum_free_bytes;
            pool_largest = info.largest_free_block;
        }
        xSemaphoreGive(s_tls_pool_lock);
    }
    UBaseType_t hwm_words = s_task ? uxTaskGetStackHighWaterMark(s_task) : 0;
    size_t hwm_bytes = (size_t)hwm_words * sizeof(StackType_t);
    snprintf(buf, len,
             "{\"active\":%s,\"mode\":\"%s\",\"buf_bytes\":%zu,\"tls_pool_size\":%zu,"
             "\"tls_pool_cur\":%zu,\"tls_pool_peak\":%zu,\"tls_pool_hs_peak\":%zu,"
             "\"tls_pool_min_free\":%zu,\"tls_pool_largest\":%zu,\"tls_max_single\":%zu,"
             "\"tls_allocs\":%" PRIu32 ",\"tls_fails\":%" PRIu32 ","
             "\"stack_total\":%u,\"stack_free\":%zu,\"stack_min_free\":%zu,"
             "\"global_free\":%zu,\"global_min_free\":%zu,\"global_largest\":%zu}",
             atomic_load(&s_tunnel_active) ? "true" : "false",
             s_using_internal_ram ? "SRAM" : "PSRAM",
             (size_t)((size_t)s_cfg.max_streams * (size_t)s_cfg.stream_rx_buf_bytes + s_ws_rx_buf_bytes + s_ws_tx_buf_bytes),
             s_tls_pool_size, pool_cur, s_tls_peak_multi_heap, s_tls_handshake_peak_multi_heap,
             pool_min_free, pool_largest, s_tls_max_single, s_tls_alloc_cnt, s_tls_fail_cnt,
             (unsigned)EH_TUNNEL_TASK_STACK, hwm_bytes, s_stack_min_free_bytes,
             g_free, g_min, g_largest);
#else
    snprintf(buf, len, "{\"active\":%s}", atomic_load(&s_tunnel_active) ? "true" : "false");
#endif
}

void eh_tunnel_wake(const char *token, const char *path)
{
    if (!atomic_load(&s_enabled) || !valid_token(token) || !valid_path(path)) return;
#ifndef EH_TUNNEL_HOST_SIM
    if (s_lock && xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) == pdTRUE) {
        strlcpy(s_wake_token, token, sizeof(s_wake_token));
        strlcpy(s_wake_path, path, sizeof(s_wake_path));
        s_wake_pending = true;
        /* Bump generation so any stale/half-open session exits promptly and reconnects. */
        atomic_fetch_add(&s_wake_gen, 1);
        xSemaphoreGive(s_lock);
    }
    if (s_wake_sem) xSemaphoreGive(s_wake_sem);
#else
    snprintf(s_wake_token, sizeof(s_wake_token), "%s", token);
    snprintf(s_wake_path, sizeof(s_wake_path), "%s", path);
    s_wake_pending = true;
    atomic_fetch_add(&s_wake_gen, 1);
#endif
}

void eh_tunnel_on_network_down(void)
{
    atomic_store(&s_session_abort, true);
}

void eh_tunnel_hello_json(cJSON *obj)
{
    if (!atomic_load(&s_enabled) || !obj) return;
    cJSON *t = cJSON_AddObjectToObject(obj, "tunnel");
    if (!t) return;
    cJSON_AddNumberToObject(t, "port", s_cfg.local_port);
    cJSON_AddNumberToObject(t, "max_streams", s_cfg.max_streams);
    cJSON_AddNumberToObject(t, "rx_window", s_cfg.stream_rx_buf_bytes);
}
