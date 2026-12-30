/* Call from an application task with networking ready after eh_agent_start().
 * SPDX-License-Identifier: MIT */
#include <stdio.h>
#include "eh_agent.h"

/* Keep the snapshot small enough to send before deep sleep. Include the app's
 * own sample times and retained events in a real device's JSON. */
esp_err_t save_reading(unsigned battery_pct, unsigned soil_pct)
{
    char json[96];
    int n = snprintf(json, sizeof(json), "{\"battery_pct\":%u,\"soil_pct\":%u}", battery_pct, soil_pct);
    if (n < 0 || (size_t)n >= sizeof(json)) return ESP_ERR_INVALID_SIZE;
    return eh_state_write(json, (size_t)n);
}

/* The application knows its own format. Only use this for a text snapshot. */
esp_err_t load_reading(char *text, size_t capacity)
{
    if (!text || !capacity) return ESP_ERR_INVALID_ARG;
    size_t size;
    esp_err_t err = eh_state_read(text, capacity - 1, &size);
    if (err == ESP_OK) text[size] = '\0';
    return err;
}

static esp_err_t read_file(void *ctx, void *data, size_t length)
{
    return fread(data, 1, length, (FILE *)ctx) == length ? ESP_OK : ESP_FAIL;
}

static esp_err_t write_file(void *ctx, const void *data, size_t length)
{
    return fwrite(data, 1, length, (FILE *)ctx) == length ? ESP_OK : ESP_FAIL;
}

/* For a binary snapshot or a bounded file of retained readings, pass a fresh
 * input stream positioned at the first byte and its exact length. */
esp_err_t save_history(FILE *input, size_t size)
{
    return eh_state_write_stream(size, read_file, input);
}

/* Use a temporary file. Replace local history only after this call and fclose()
 * both succeed. On failure discard the temporary file. */
esp_err_t load_history(FILE *temporary)
{
    return eh_state_read_stream(write_file, temporary);
}
