/* Only the transmit power calls used by eh_tx_power.c. */
#pragma once
#include <stdint.h>
#include "esp_err.h"
#define ESP_ERR_WIFI_NOT_STARTED 0x3002
esp_err_t esp_wifi_set_max_tx_power(int8_t power);
esp_err_t esp_wifi_get_max_tx_power(int8_t *power);
