/*
 * Host harness compiling the production src/eh_tunnel.c directly against POSIX sockets
 * and instrumented PSRAM pre-allocation counters.
 * SPDX-License-Identifier: MIT
 */
#include <assert.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_ERR_NO_MEM 0x101
#define ESP_ERR_INVALID_ARG 0x102
#define ESP_ERR_INVALID_STATE 0x103
#define ESP_ERR_INVALID_SIZE 0x104
#define ESP_ERR_NOT_FOUND 0x105
#define ESP_ERR_NOT_SUPPORTED 0x106

typedef int esp_err_t;
#define MALLOC_CAP_SPIRAM (1u << 10)
#define MALLOC_CAP_8BIT (1u << 2)
#define MALLOC_CAP_INTERNAL (1u << 11)

#ifndef TEST_SPIRAM_TOTAL_BYTES
#define TEST_SPIRAM_TOTAL_BYTES (8 * 1024 * 1024)
#endif

static size_t g_spiram_total = TEST_SPIRAM_TOTAL_BYTES;
static int g_fail_alloc_on = 0; /* 1-based alloc index to fail, 0 = never */
static int g_alloc_calls = 0;
static int g_live_allocs = 0;
static bool g_forbid_alloc = false;
static uint32_t g_caps_seen = 0;

static void *tracked_malloc(size_t n, uint32_t caps)
{
    assert((caps & (MALLOC_CAP_SPIRAM | MALLOC_CAP_INTERNAL)) != 0);
    assert(!g_forbid_alloc && "Unexpected runtime allocation after eh_tunnel_enable()");
    g_caps_seen |= caps;
    g_alloc_calls++;
    if (g_fail_alloc_on > 0 && g_alloc_calls == g_fail_alloc_on) return NULL;
    void *p = malloc(n);
    if (p) g_live_allocs++;
    return p;
}

static void *tracked_calloc(size_t count, size_t size, uint32_t caps)
{
    assert((caps & (MALLOC_CAP_SPIRAM | MALLOC_CAP_INTERNAL)) != 0);
    assert(!g_forbid_alloc && "Unexpected runtime allocation after eh_tunnel_enable()");
    g_caps_seen |= caps;
    g_alloc_calls++;
    if (g_fail_alloc_on > 0 && g_alloc_calls == g_fail_alloc_on) return NULL;
    void *p = calloc(count, size);
    if (p) g_live_allocs++;
    return p;
}

#define heap_caps_malloc(n, caps) tracked_malloc((n), (caps))
#define heap_caps_calloc(c, s, caps) tracked_calloc((c), (s), (caps))
#define heap_caps_get_total_size(caps) ((caps) & MALLOC_CAP_SPIRAM ? g_spiram_total : 256 * 1024)

static void tracked_free(void *p)
{
    if (p) {
        g_live_allocs--;
        free(p);
    }
}

static int64_t esp_timer_get_time(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000LL + (int64_t)ts.tv_nsec / 1000LL;
}

static void esp_fill_random(void *buf, size_t len)
{
    static uint32_t seed = 0x12345678u;
    uint8_t *p = buf;
    for (size_t i = 0; i < len; i++) {
        seed = seed * 1664525u + 1013904223u;
        p[i] = (uint8_t)(seed >> 24);
    }
}

static const char *esp_err_to_name(esp_err_t e)
{
    switch (e) {
    case ESP_OK: return "ESP_OK";
    case ESP_ERR_NO_MEM: return "ESP_ERR_NO_MEM";
    case ESP_ERR_INVALID_ARG: return "ESP_ERR_INVALID_ARG";
    case ESP_ERR_INVALID_STATE: return "ESP_ERR_INVALID_STATE";
    case ESP_ERR_NOT_SUPPORTED: return "ESP_ERR_NOT_SUPPORTED";
    default: return "ESP_FAIL";
    }
}

static char g_logs[4096];
static void log_append(const char *lvl, const char *fmt, ...)
{
    size_t used = strlen(g_logs);
    if (used >= sizeof(g_logs) - 2) return;
    int w = snprintf(g_logs + used, sizeof(g_logs) - used, "[%s] ", lvl);
    if (w > 0) used += (size_t)w;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_logs + used, sizeof(g_logs) - used, fmt, ap);
    va_end(ap);
    used = strlen(g_logs);
    if (used + 1 < sizeof(g_logs)) {
        g_logs[used] = '\n';
        g_logs[used + 1] = '\0';
    }
}

#define ESP_LOGE(tag, fmt, ...) log_append("E", fmt, ##__VA_ARGS__)
#define ESP_LOGW(tag, fmt, ...) log_append("W", fmt, ##__VA_ARGS__)
#define ESP_LOGI(tag, fmt, ...) log_append("I", fmt, ##__VA_ARGS__)

static bool g_has_ip = true;
bool eh_net_has_ip(void) { return g_has_ip; }
esp_err_t eh_hub_host(char *buf, size_t len)
{
    snprintf(buf, len, "127.0.0.1");
    return ESP_OK;
}

typedef struct cJSON cJSON;
typedef struct eh_out eh_out_t;
typedef struct esp_partition esp_partition_t;
typedef struct esp_http_client *esp_http_client_handle_t;
#include <cjson/cJSON.h>

#define EH_TUNNEL_HOST_SIM 1
#define free(p) tracked_free(p)
#include "src/eh_tunnel.c"
#undef free

static void *delayed_wake_thread(void *arg)
{
    int delay_ms = *(int *)arg;
    struct timespec ts = { .tv_sec = delay_ms / 1000, .tv_nsec = (delay_ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
    eh_tunnel_wake("tok_preempt_new", "/api/device/tunnel/dev-1");
    return NULL;
}

int main(int argc, char **argv)
{
    signal(SIGPIPE, SIG_IGN);
    if (argc < 2) {
        fprintf(stderr, "usage: %s <check|check-sram|oom|no-psram-runtime|session> ...\n", argv[0]);
        return 2;
    }

    if (strcmp(argv[1], "check") == 0) {
        eh_tunnel_config_t cfg = EH_TUNNEL_CONFIG_DEFAULT();
        if (argc >= 3) cfg.max_streams = (uint8_t)atoi(argv[2]);
        esp_err_t r = eh_tunnel_enable(&cfg);
        printf("rc=%s allocs=%d live=%d\n", esp_err_to_name(r), g_alloc_calls, g_live_allocs);
        if (r == ESP_OK) {
            /* Double-enable must fail with ESP_ERR_INVALID_STATE. */
            assert(eh_tunnel_enable(&cfg) == ESP_ERR_INVALID_STATE);
            /* Verify hello JSON reports configured port and max_streams. */
            cJSON *hello = cJSON_CreateObject();
            eh_tunnel_hello_json(hello);
            cJSON *t = cJSON_GetObjectItem(hello, "tunnel");
            assert(t && cJSON_GetObjectItem(t, "port")->valueint == cfg.local_port);
            assert(cJSON_GetObjectItem(t, "max_streams")->valueint == cfg.max_streams);
            assert(cJSON_GetObjectItem(t, "rx_window")->valueint == (int)cfg.stream_rx_buf_bytes);
            cJSON_Delete(hello);
            /* Reject CRLF / whitespace / query injection in wake parameters. */
            s_wake_pending = false;
            eh_tunnel_wake("bad\r\ntok", "/api/device/tunnel/dev-1");
            assert(!s_wake_pending);
            eh_tunnel_wake("tok_ok", "/api/device/tunnel/dev-1\r\nX-Injected: 1");
            assert(!s_wake_pending);
            eh_tunnel_wake("tok_ok", "/api/device/tunnel/dev-1?extra=1");
            assert(!s_wake_pending);
            eh_tunnel_wake("tok_ok", "/api/device/tunnel/dev-1");
            assert(s_wake_pending);
            assert(eh_tunnel_disable() == ESP_OK);
            assert(g_live_allocs == 0);
        } else {
            assert(g_live_allocs == 0);
        }
        return r == ESP_OK ? 0 : 1;
    }

    if (strcmp(argv[1], "oom") == 0) {
        g_fail_alloc_on = argc >= 3 ? atoi(argv[2]) : 3;
        eh_tunnel_config_t cfg = EH_TUNNEL_CONFIG_DEFAULT();
        esp_err_t r = eh_tunnel_enable(&cfg);
        assert(r == ESP_ERR_NO_MEM);
        assert(g_live_allocs == 0);
        printf("oom_clean=1 failed_at=%d\n", g_fail_alloc_on);
        return 0;
    }

    if (strcmp(argv[1], "no-psram-runtime") == 0) {
        /* CONFIG_SPIRAM=y, but the board reports no PSRAM at runtime. */
        g_spiram_total = 0;
        eh_tunnel_config_t cfg = EH_TUNNEL_CONFIG_DEFAULT();
        esp_err_t r = eh_tunnel_enable(&cfg);
        const char *mode = r == ESP_OK ? (s_using_internal_ram ? "SRAM" : "PSRAM") : "none";
        bool spiram_used = (g_caps_seen & MALLOC_CAP_SPIRAM) != 0;
        if (r == ESP_OK) assert(eh_tunnel_disable() == ESP_OK);
        assert(g_live_allocs == 0);
        printf("runtime_no_psram rc=%s mode=%s spiram_used=%d\n", esp_err_to_name(r), mode, spiram_used);
        return 0;
    }

    if (strcmp(argv[1], "check-sram") == 0) {
        /* No-PSRAM build: EH_TUNNEL_CONFIG_NO_PSRAM() must stay in internal SRAM. */
        eh_tunnel_config_t cfg = EH_TUNNEL_CONFIG_NO_PSRAM();
        if (argc >= 3) cfg.tls_pool_bytes = (uint32_t)atoi(argv[2]);
        esp_err_t r = eh_tunnel_enable(&cfg);
        size_t buf_bytes = 0;
        const char *mode = "none";
        if (r == ESP_OK) {
            buf_bytes = (size_t)cfg.max_streams * cfg.stream_rx_buf_bytes + s_ws_rx_buf_bytes + s_ws_tx_buf_bytes;
            mode = s_using_internal_ram ? "SRAM" : "PSRAM";
            assert(eh_tunnel_disable() == ESP_OK);
        }
        assert(g_live_allocs == 0);
        printf("rc=%s mode=%s buf_bytes=%zu spiram_used=%d allocs=%d\n", esp_err_to_name(r), mode, buf_bytes,
               (g_caps_seen & MALLOC_CAP_SPIRAM) != 0, g_alloc_calls);
        return 0;
    }

    if (strcmp(argv[1], "session") == 0 || strcmp(argv[1], "session-after-net-down") == 0 ||
        strcmp(argv[1], "session-preempt-wake") == 0) {
        /* args: ws_host ws_port ws_path token local_port max_streams rx_window idle_sec [tx_bytes] */
        assert(argc >= 10);
        bool pre_abort = strcmp(argv[1], "session-after-net-down") == 0;
        bool preempt_wake = strcmp(argv[1], "session-preempt-wake") == 0;
        const char *ws_host = argv[2];
        uint16_t ws_port = (uint16_t)atoi(argv[3]);
        const char *ws_path = argv[4];
        const char *token = argv[5];
        uint16_t local_port = (uint16_t)atoi(argv[6]);
        uint8_t max_streams = (uint8_t)atoi(argv[7]);
        uint32_t rx_window = (uint32_t)atoi(argv[8]);
        uint32_t idle_sec = (uint32_t)atoi(argv[9]);

        eh_tunnel_config_t cfg = {
            .local_port = local_port,
            .max_streams = max_streams,
            .stream_rx_buf_bytes = rx_window,
            .stream_tx_buf_bytes = argc >= 11 ? (uint32_t)atoi(argv[10]) : 4096,
            .idle_timeout_sec = idle_sec,
        };
        esp_err_t r = eh_tunnel_enable(&cfg);
        if (r != ESP_OK) {
            fprintf(stderr, "eh_tunnel_enable failed: %s\n%s", esp_err_to_name(r), g_logs);
            return 1;
        }
        int allocs_before = g_alloc_calls;
        /* Lock allocations: ZERO heap allocations permitted while tunnel handles traffic! */
        g_forbid_alloc = true;

        if (pre_abort) {
            /* Simulate a prior network loss before a fresh wake arrives. */
            eh_tunnel_on_network_down();
        }

        pthread_t wake_tid;
        int wake_delay_ms = 250;
        if (preempt_wake) {
            assert(pthread_create(&wake_tid, NULL, delayed_wake_thread, &wake_delay_ms) == 0);
        }

        char host_hdr[128];
        snprintf(host_hdr, sizeof(host_hdr), "%s:%u", ws_host, (unsigned)ws_port);
        run_tunnel_session(ws_host, ws_port, host_hdr, ws_path, token);

        if (preempt_wake) {
            pthread_join(wake_tid, NULL);
        }

        assert(g_alloc_calls == allocs_before);
        g_forbid_alloc = false;
        assert(eh_tunnel_disable() == ESP_OK);
        assert(g_live_allocs == 0);
        printf("session_ok=1 runtime_allocs=0 live_after_disable=0\n%s", g_logs);
        return 0;
    }

    return 2;
}
