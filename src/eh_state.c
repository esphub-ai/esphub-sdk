/* On-demand Device State over the provisioned Hub HTTPS connection.
 * SPDX-License-Identifier: MIT */
#include <string.h>
#include <strings.h>
#include "eh_agent_ext.h"
#include "esp_crt_bundle.h"

#define STATE_PATH "/api/device/state"
#define CHUNK 512

/* A proxy may use chunked transfer encoding. Check the snapshot size independently
 * of HTTP framing, including when the device deliberately stored an empty object. */
static esp_err_t on_header(esp_http_client_event_t *event)
{
    if (event->event_id != HTTP_EVENT_ON_HEADER ||
        strcasecmp(event->header_key, "X-EspHub-State-Size") != 0) return ESP_OK;
    const char *p = event->header_value;
    size_t size = 0;
    if (!p || !*p) return ESP_OK;
    for (; *p; ++p) {
        if (*p < '0' || *p > '9') return ESP_OK;
        size = size * 10 + (*p - '0');
        if (size > EH_STATE_MAX_BYTES) return ESP_OK;
    }
    *(size_t *)event->user_data = size;
    return ESP_OK;
}

static esp_err_t open_state(esp_http_client_handle_t *client, bool upload, size_t size, size_t *reported)
{
    char url[sizeof("https://") + EH_HUB_HOST_MAX + sizeof(STATE_PATH)];
    esp_err_t err = eh_hub_http_base(url, sizeof(url) - sizeof(STATE_PATH) + 1);
    if (err != ESP_OK) return err;
    strcat(url, STATE_PATH);
    esp_http_client_config_t config = {
        .url = url,
        .method = upload ? HTTP_METHOD_PUT : HTTP_METHOD_GET,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .disable_auto_redirect = true,
        .timeout_ms = 10000,
        .event_handler = on_header,
        .user_data = reported,
    };
    *client = esp_http_client_init(&config);
    if (!*client) return ESP_ERR_NO_MEM;
    eh_http_apply_auth(*client);
    err = esp_http_client_set_header(*client, "Accept-Encoding", "identity");
    if (err == ESP_OK && upload)
        err = esp_http_client_set_header(*client, "Content-Type", "application/octet-stream");
    if (err == ESP_OK) err = esp_http_client_open(*client, (int)size);
    if (err != ESP_OK) esp_http_client_cleanup(*client);
    return err;
}

esp_err_t eh_state_write_stream(size_t size, eh_state_source_t source, void *ctx)
{
    if (size > EH_STATE_MAX_BYTES) return ESP_ERR_INVALID_SIZE;
    if (size && !source) return ESP_ERR_INVALID_ARG;
    esp_http_client_handle_t client;
    size_t reported = SIZE_MAX;
    esp_err_t err = open_state(&client, true, size, &reported);
    if (err != ESP_OK) return err;
    char buf[CHUNK];
    for (size_t left = size; left;) {
        size_t length = left < sizeof(buf) ? left : sizeof(buf);
        err = source(ctx, buf, length);
        if (err != ESP_OK) goto done;
        for (size_t sent = 0; sent < length;) {
            int n = esp_http_client_write(client, buf + sent, (int)(length - sent));
            if (n <= 0) {
                err = ESP_FAIL;
                goto done;
            }
            sent += n;
        }
        left -= length;
    }
    if (esp_http_client_fetch_headers(client) < 0 ||
        esp_http_client_get_status_code(client) != 204 || reported != size) err = ESP_FAIL;
done:
    esp_http_client_cleanup(client);
    return err;
}

static esp_err_t download(eh_state_sink_t sink, void *ctx, size_t capacity, size_t *size)
{
    esp_http_client_handle_t client;
    size_t reported = SIZE_MAX;
    esp_err_t err = open_state(&client, false, 0, &reported);
    if (err != ESP_OK) return err;
    int64_t length = esp_http_client_fetch_headers(client);
    int status = esp_http_client_get_status_code(client);
    err = ESP_FAIL;
    if (length < 0) goto done;
    if (status == 404) {
        err = ESP_ERR_NOT_FOUND;
        goto done;
    }
    if (status != 200 || reported == SIZE_MAX || (length > 0 && (uint64_t)length != reported)) goto done;
    if (reported > capacity) {
        *size = reported;
        err = ESP_ERR_INVALID_SIZE;
        goto done;
    }
    char buf[CHUNK];
    size_t received = 0;
    for (;;) {
        int n = esp_http_client_read(client, buf, sizeof(buf));
        if (n < 0 || (size_t)n > reported - received) goto done;
        if (n == 0) break;
        esp_err_t result = sink(ctx, buf, n);
        if (result != ESP_OK) {
            err = result;
            goto done;
        }
        received += n;
    }
    if (received == reported && esp_http_client_is_complete_data_received(client)) {
        *size = received;
        err = ESP_OK;
    }
done:
    esp_http_client_cleanup(client);
    return err;
}

esp_err_t eh_state_read_stream(eh_state_sink_t sink, void *ctx)
{
    if (!sink) return ESP_ERR_INVALID_ARG;
    size_t size;
    return download(sink, ctx, EH_STATE_MAX_BYTES, &size);
}

static esp_err_t from_buffer(void *ctx, void *data, size_t length)
{
    const uint8_t **p = ctx;
    memcpy(data, *p, length);
    *p += length;
    return ESP_OK;
}

esp_err_t eh_state_write(const void *data, size_t size)
{
    if (size && !data) return ESP_ERR_INVALID_ARG;
    const uint8_t *p = data;
    return eh_state_write_stream(size, from_buffer, &p);
}

static esp_err_t to_buffer(void *ctx, const void *data, size_t length)
{
    uint8_t **p = ctx;
    memcpy(*p, data, length);
    *p += length;
    return ESP_OK;
}

esp_err_t eh_state_read(void *data, size_t capacity, size_t *size)
{
    if (!size || (capacity && !data)) return ESP_ERR_INVALID_ARG;
    *size = 0;
    uint8_t *p = data;
    return download(to_buffer, &p, capacity, size);
}
