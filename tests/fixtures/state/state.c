/* Exercise the production state client against a fragmenting HTTPS transport.
 * SPDX-License-Identifier: MIT */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "eh_agent_ext.h"

static struct esp_http_client {
    esp_http_client_config_t config;
    bool active, auth, binary, identity;
    size_t length, position;
} client;

static int status;
static bool chunked, incomplete, broken, unavailable, open_failure;
static const char *header;
static size_t body_size, opens;
static const uint8_t sample[] = {0, 1, 0xff, 2, 0};
static uint8_t byte_at(size_t i) { return sample[i % sizeof(sample)]; }

esp_err_t eh_hub_http_base(char *buf, size_t len)
{
    if (unavailable) return ESP_ERR_INVALID_STATE;
    assert(snprintf(buf, len, "https://hub.example") < (int)len);
    return ESP_OK;
}

esp_err_t esp_crt_bundle_attach(void *cfg) { return ESP_OK; }

esp_http_client_handle_t esp_http_client_init(const esp_http_client_config_t *config)
{
    assert(!client.active);
    assert(!strcmp(config->url, "https://hub.example/api/device/state"));
    assert(config->crt_bundle_attach == esp_crt_bundle_attach && config->disable_auto_redirect);
    client = (struct esp_http_client){.config = *config, .active = true};
    opens++;
    return &client;
}

void eh_http_apply_auth(esp_http_client_handle_t c) { c->auth = true; }

esp_err_t esp_http_client_set_header(esp_http_client_handle_t c, const char *key, const char *value)
{
    if (!strcmp(key, "Content-Type")) c->binary = !strcmp(value, "application/octet-stream");
    if (!strcmp(key, "Accept-Encoding")) c->identity = !strcmp(value, "identity");
    return ESP_OK;
}

esp_err_t esp_http_client_open(esp_http_client_handle_t c, int length)
{
    assert(c->auth && c->identity);
    assert(c->config.method == HTTP_METHOD_PUT ? c->binary : length == 0);
    c->length = length;
    return open_failure ? ESP_ERR_TIMEOUT : ESP_OK;
}

int esp_http_client_write(esp_http_client_handle_t c, const char *buf, int len)
{
    assert(c->config.method == HTTP_METHOD_PUT && len > 0 && len <= 512);
    if (broken && c->position) return 0;
    if (len > 37) len = 37;
    for (int i = 0; i < len; ++i) assert((uint8_t)buf[i] == byte_at(c->position++));
    return len;
}

int64_t esp_http_client_fetch_headers(esp_http_client_handle_t c)
{
    assert(c->position == c->length);
    if (header) {
        esp_http_client_event_t event = {HTTP_EVENT_ON_HEADER, "x-esphub-state-size", header, c->config.user_data};
        c->config.event_handler(&event);
    }
    return chunked || c->config.method == HTTP_METHOD_PUT ? 0 : (int64_t)body_size;
}

int esp_http_client_get_status_code(esp_http_client_handle_t c) { return status; }

int esp_http_client_read(esp_http_client_handle_t c, char *buf, int len)
{
    assert(c->config.method == HTTP_METHOD_GET && len > 0 && len <= 512);
    if (broken && c->position) return -1;
    if (len > 103) len = 103;
    if ((size_t)len > body_size - c->position) len = body_size - c->position;
    for (int i = 0; i < len; ++i) buf[i] = byte_at(c->position++);
    return len;
}

bool esp_http_client_is_complete_data_received(esp_http_client_handle_t c)
{
    return !incomplete && c->position == body_size;
}

esp_err_t esp_http_client_cleanup(esp_http_client_handle_t c)
{
    assert(c->active);
    c->active = false;
    return ESP_OK;
}

static esp_err_t source(void *ctx, void *data, size_t len)
{
    assert(len && len <= 512);
    size_t *pos = ctx;
    if (!pos) return ESP_ERR_TIMEOUT;
    for (size_t i = 0; i < len; ++i) ((uint8_t *)data)[i] = byte_at((*pos)++);
    return ESP_OK;
}

static esp_err_t sink(void *ctx, const void *data, size_t len)
{
    assert(len && len <= 512);
    size_t *pos = ctx;
    if (!pos) return ESP_ERR_TIMEOUT;
    for (size_t i = 0; i < len; ++i) assert(((const uint8_t *)data)[i] == byte_at((*pos)++));
    return ESP_OK;
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    size_t n = 0;
    uint8_t buf[sizeof(sample)] = {42};
    if (!strcmp(argv[1], "buffers")) {
        status = 404;
        assert(eh_state_read(buf, sizeof(buf), &n) == ESP_ERR_NOT_FOUND);
        header = "0";
        status = 204;
        assert(eh_state_write(NULL, 0) == ESP_OK);
        status = 200;
        assert(eh_state_read(NULL, 0, &n) == ESP_OK && n == 0);
        header = "5";
        status = 204;
        assert(eh_state_write(sample, sizeof(sample)) == ESP_OK);
        status = 200;
        body_size = sizeof(sample);
        assert(eh_state_read(NULL, 0, &n) == ESP_ERR_INVALID_SIZE && n == body_size);
        assert(eh_state_read(buf, sizeof(buf) - 1, &n) == ESP_ERR_INVALID_SIZE && n == body_size && buf[0] == 42);
        assert(eh_state_read(buf, sizeof(buf), &n) == ESP_OK && n == body_size);
        assert(!memcmp(buf, sample, sizeof(buf)));
    } else if (!strcmp(argv[1], "stream")) {
        status = 204;
        header = "1048576";
        assert(eh_state_write_stream(EH_STATE_MAX_BYTES, source, &n) == ESP_OK && n == 1048576);
        status = 200;
        body_size = EH_STATE_MAX_BYTES;
        chunked = true;
        n = 0;
        assert(eh_state_read_stream(sink, &n) == ESP_OK && n == body_size);
    } else if (!strcmp(argv[1], "invalid")) {
        assert(eh_state_write_stream(1048577, source, &n) == ESP_ERR_INVALID_SIZE);
        assert(eh_state_write(NULL, 1) == ESP_ERR_INVALID_ARG);
        assert(eh_state_write_stream(1, NULL, NULL) == ESP_ERR_INVALID_ARG);
        assert(eh_state_read(NULL, 1, &n) == ESP_ERR_INVALID_ARG);
        assert(eh_state_read(buf, 1, NULL) == ESP_ERR_INVALID_ARG);
        assert(eh_state_read_stream(NULL, NULL) == ESP_ERR_INVALID_ARG);
        unavailable = true;
        assert(eh_state_write(sample, 1) == ESP_ERR_INVALID_STATE);
        assert(!opens);
    } else if (!strcmp(argv[1], "interrupted")) {
        open_failure = true;
        assert(eh_state_write(sample, 1) == ESP_ERR_TIMEOUT);
        open_failure = false;
        assert(eh_state_write_stream(1024, source, NULL) == ESP_ERR_TIMEOUT);
        broken = true;
        assert(eh_state_write_stream(1024, source, &n) == ESP_FAIL);
        status = 200;
        header = "1024";
        body_size = 1024;
        n = 0;
        assert(eh_state_read_stream(sink, &n) == ESP_FAIL && n == 103);
        broken = false;
        assert(eh_state_read_stream(sink, NULL) == ESP_ERR_TIMEOUT);
        chunked = true;
        body_size = 1023;
        n = 0;
        assert(eh_state_read_stream(sink, &n) == ESP_FAIL);
        body_size = 1025;
        n = 0;
        assert(eh_state_read_stream(sink, &n) == ESP_FAIL);
        body_size = 1024;
        incomplete = true;
        n = 0;
        assert(eh_state_read_stream(sink, &n) == ESP_FAIL);
    } else if (!strcmp(argv[1], "response")) {
        status = 401;
        assert(eh_state_write(sample, sizeof(sample)) == ESP_FAIL);
        status = 302;
        assert(eh_state_read(buf, sizeof(buf), &n) == ESP_FAIL);
        status = 200;
        body_size = 5;
        const char *bad[] = {NULL, "", "-1", "5x", "6", "1048577", "9999999999999999999999"};
        for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i) {
            header = bad[i];
            assert(eh_state_read(buf, sizeof(buf), &n) == ESP_FAIL);
        }
        status = 204;
        header = "4";
        assert(eh_state_write(sample, sizeof(sample)) == ESP_FAIL);
    } else assert(0);
    assert(!client.active);
    return 0;
}
