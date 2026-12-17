/* Only the ESP-IDF MAC API used by eh_wifi_mac(). */
#pragma once
#include <stdint.h>
#include <string.h>
#include "esp_err.h"

typedef enum { ESP_MAC_WIFI_STA, ESP_MAC_WIFI_SOFTAP } esp_mac_type_t;

static inline esp_err_t esp_read_mac(uint8_t *mac, esp_mac_type_t type)
{
    (void)type;
    memset(mac, 0, 6);
    return ESP_OK;
}
