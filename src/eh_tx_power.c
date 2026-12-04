/* Wi-Fi transmit power ceiling, shared by the EspHub Launcher and apps.
 *
 *  - NVS eh/txq (u8, 0.25 dBm steps, 8-84) holds the configured ceiling. Without it the SDK uses
 *    CONFIG_EH_WIFI_TX_POWER_DEFAULT, 34 (8.5 dBm). Boards whose regulator sags during full-power
 *    bursts reset while they associate, and the Hub can raise a low ceiling but cannot reach a
 *    device that keeps resetting.
 *  - The SDK applies the ceiling when it starts its station and when it changes the radio mode.
 *    An app that owns Wi-Fi calls eh_wifi_apply_tx_power() after esp_wifi_start(); a change also
 *    reaches its running driver.
 *  - A change made during a Hub session is a trial, recorded in eh/txt. After 60 s it is saved if
 *    the Hub session is up and Wi-Fi has not disconnected; otherwise the previous ceiling returns.
 *    A restart during the trial restores the previous ceiling at boot.
 *
 * SPDX-License-Identifier: MIT */
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "sdkconfig.h"
#include "eh_priv.h"

#if !CONFIG_EH_NET_OPENETH
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "cJSON.h"

#define KEY_SAVED EH_KEY_TX_POWER
#define KEY_TRIAL EH_KEY_TX_TRIAL
#define NONE 0xff
#define TRIAL_US (60LL * 1000 * 1000)

static SemaphoreHandle_t s_mu;
static esp_timer_handle_t s_timer;
static int s_saved;           /* 0: the default */
static int s_trial = -1;      /* -1: none, 0: the default, else 0.25 dBm */
static int s_rolled_back = -1; /* last trial that was not kept, as s_trial */
static atomic_bool s_dropped;   /* Wi-Fi disconnected during the trial */
static atomic_bool s_due;       /* the trial timer fired; the agent task decides */

static bool valid(int q) { return q >= 8 && q <= 84; }
static void lock(void) { if (s_mu) xSemaphoreTake(s_mu, portMAX_DELAY); }
static void unlock(void) { if (s_mu) xSemaphoreGive(s_mu); }

static int resolve(int q) { return q ? q : CONFIG_EH_WIFI_TX_POWER_DEFAULT; }

/* Caller holds the lock. Fails harmlessly while the driver is stopped. */
static void apply_locked(void)
{
    esp_wifi_set_max_tx_power((int8_t)resolve(s_trial >= 0 ? s_trial : s_saved));
}

static const char *dbm(int q, char buf[12])
{
    static const char *const quarter[] = {"", ".25", ".5", ".75"};
    bool neg = q < 0;
    unsigned mag = neg ? (unsigned)(-(q + 1)) + 1u : (unsigned)q;
    snprintf(buf, 12, "%s%u%s", neg ? "-" : "", mag / 4u, quarter[mag % 4u]);
    return buf;
}

/* esp_timer callbacks must not block, so the NVS write happens in the agent task. */
static void trial_due(void *arg)
{
    (void)arg;
    atomic_store(&s_due, true);
    eh_agent_notify();
}

void eh_tx_power_service(void)
{
    if (!atomic_exchange(&s_due, false)) return;
    lock();
    if (s_trial < 0) {
        unlock();
        return;
    }
    int q = s_trial;
    bool keep = eh_connected() && !atomic_load(&s_dropped);
    if (keep) {
        keep = (q ? eh_nvs_set_u8(KEY_SAVED, (uint8_t)q) : eh_nvs_erase(KEY_SAVED)) == ESP_OK;
        if (keep) s_saved = q;
    }
    eh_nvs_erase(KEY_TRIAL);
    s_trial = -1;
    if (!keep) s_rolled_back = q;
    apply_locked();
    unlock();
    char b[12];
    if (keep)
        ESP_LOGI(EH_TAG, "wifi: saved transmit power %s dBm", dbm(resolve(q), b));
    else
        ESP_LOGW(EH_TAG, "wifi: transmit power %s dBm was not kept; restored the previous ceiling",
                 dbm(resolve(q), b));
    cJSON *data = cJSON_CreateObject();
    if (data) {
        cJSON_AddNumberToObject(data, "qdbm", resolve(q));
        cJSON_AddBoolToObject(data, "kept", keep);
    }
    eh_event_json("wifi.tx_power", data);
}

void eh_tx_power_boot(void)
{
    if (!s_mu) s_mu = xSemaphoreCreateMutex();
    int saved = eh_nvs_get_u8(KEY_SAVED, 0);
    s_saved = valid(saved) ? saved : 0;
    int trial = eh_nvs_get_u8(KEY_TRIAL, NONE);
    if (trial != NONE) {
        s_rolled_back = trial;
        eh_nvs_erase(KEY_TRIAL);
        ESP_LOGW(EH_TAG, "wifi: restarted during a transmit power trial; kept the previous ceiling");
    }
    if (!s_timer) {
        const esp_timer_create_args_t args = {.callback = trial_due, .name = "eh_tx_power"};
        if (esp_timer_create(&args, &s_timer) != ESP_OK) s_timer = NULL;
    }
}

void eh_wifi_apply_tx_power(void)
{
    lock();
    apply_locked();
    unlock();
}

void eh_tx_power_on_disconnected(void) { atomic_store(&s_dropped, true); }

/* q: 0.25 dBm steps, or 0 for the default. */
static esp_err_t set(int q, bool *trial)
{
    lock();
    *trial = s_timer && eh_connected();
    esp_err_t e;
    if (*trial) {
        e = eh_nvs_set_u8(KEY_TRIAL, (uint8_t)q);
        if (e == ESP_OK) {
            esp_timer_stop(s_timer);
            atomic_store(&s_due, false);
            s_trial = q;
            atomic_store(&s_dropped, false);
            e = esp_timer_start_once(s_timer, TRIAL_US);
            if (e != ESP_OK) {
                eh_nvs_erase(KEY_TRIAL);
                s_trial = -1;
            }
        }
    } else {
        /* Without a Hub session the request comes from USB, where a bad value can be undone. */
        e = q ? eh_nvs_set_u8(KEY_SAVED, (uint8_t)q) : eh_nvs_erase(KEY_SAVED);
        if (e == ESP_OK) {
            s_saved = q;
            if (s_trial >= 0) {
                if (s_timer) esp_timer_stop(s_timer);
                atomic_store(&s_due, false);
                eh_nvs_erase(KEY_TRIAL);
                s_trial = -1;
            }
        }
    }
    if (e == ESP_OK) {
        s_rolled_back = -1;
        apply_locked();
    }
    unlock();
    return e;
}

void eh_tx_power_json(cJSON *o)
{
    cJSON *t = cJSON_AddObjectToObject(o, "tx_power");
    if (!t) return;
    int8_t now;
    if (esp_wifi_get_max_tx_power(&now) == ESP_OK)
        cJSON_AddNumberToObject(t, "qdbm", now);
    else
        cJSON_AddNullToObject(t, "qdbm");
    lock();
    if (s_saved)
        cJSON_AddNumberToObject(t, "saved", s_saved);
    else
        cJSON_AddNullToObject(t, "saved");
    cJSON_AddNumberToObject(t, "default", CONFIG_EH_WIFI_TX_POWER_DEFAULT);
    if (s_trial >= 0) cJSON_AddNumberToObject(t, "trial", resolve(s_trial));
    if (s_rolled_back >= 0) cJSON_AddNumberToObject(t, "rolled_back", resolve(s_rolled_back));
    unlock();
}

static void describe(eh_out_t *out)
{
    char a[12], b[12];
    int8_t now;
    if (esp_wifi_get_max_tx_power(&now) == ESP_OK)
        eh_outf(out, "transmit power %s dBm", dbm(now, a));
    else
        eh_outf(out, "transmit power: Wi-Fi off");
    lock();
    if (s_saved)
        eh_outf(out, "; saved %s dBm", dbm(s_saved, b));
    else
        eh_outf(out, "; saved: default (%s dBm)", dbm(CONFIG_EH_WIFI_TX_POWER_DEFAULT, b));
    if (s_trial >= 0)
        eh_outf(out, "; trying %s dBm, saved after 60 s if the Hub session stays up", dbm(resolve(s_trial), a));
    if (s_rolled_back >= 0)
        eh_outf(out, "; %s dBm was not kept", dbm(resolve(s_rolled_back), a));
    unlock();
    eh_outf(out, "\n");
}

int eh_tx_power_cmd(int argc, char **argv, eh_out_t *out)
{
    if (argc == 0) {
        describe(out);
        return 0;
    }
    int q = 0;
    if (strcmp(argv[0], "default") != 0) {
        char *end;
        double value = strtod(argv[0], &end);
        q = end != argv[0] && !*end && value >= 2 && value <= 20 ? (int)(value * 4 + 0.5) : 0;
        if (!valid(q)) {
            eh_outf(out, "usage: wifi tx_power [<dBm 2-20> | default]\n");
            return 1;
        }
    }
    bool trial;
    esp_err_t e = set(q, &trial);
    if (e != ESP_OK) {
        eh_outf(out, "failed to save transmit power: " EH_ERR_FMT "\n", EH_ERR_ARG(e));
        return 1;
    }
    describe(out);
    return 0;
}

#else /* QEMU / OpenCores Ethernet: no Wi-Fi */
void eh_tx_power_boot(void) { }
void eh_tx_power_service(void) { }
void eh_wifi_apply_tx_power(void) { }
void eh_tx_power_on_disconnected(void) { }
void eh_tx_power_json(cJSON *o) { (void)o; }
int eh_tx_power_cmd(int argc, char **argv, eh_out_t *out)
{
    (void)argc;
    (void)argv;
    eh_outf(out, "transmit power: no Wi-Fi\n");
    return 1;
}
#endif
