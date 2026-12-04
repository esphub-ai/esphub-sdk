/* Host harness for src/eh_tx_power.c: NVS, the Hub session, esp_timer and the Wi-Fi driver are
 * simulated; each scenario runs in a fresh process so the module's statics start clean. */
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "eh_priv.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/semphr.h"

/* ---- NVS eh/txq and eh/txt ---- */
static int nvs_txq = -1, nvs_txt = -1; /* -1: absent */
static bool nvs_fail;
static int *slot(const char *key)
{
    if (!strcmp(key, "txq")) return &nvs_txq;
    if (!strcmp(key, "txt")) return &nvs_txt;
    assert(false);
    return NULL;
}
uint8_t eh_nvs_get_u8(const char *key, uint8_t def) { int v = *slot(key); return v < 0 ? def : (uint8_t)v; }
esp_err_t eh_nvs_set_u8(const char *key, uint8_t val)
{
    if (nvs_fail) return ESP_FAIL;
    *slot(key) = val;
    return ESP_OK;
}
esp_err_t eh_nvs_erase(const char *key)
{
    if (nvs_fail) return ESP_FAIL;
    *slot(key) = -1;
    return ESP_OK;
}

/* ---- Hub session and events ---- */
static bool hub_up;
bool eh_connected(void) { return hub_up; }
static int events, last_qdbm = -1, last_kept = -1;
void eh_event_json(const char *name, cJSON *data)
{
    assert(!strcmp(name, "wifi.tx_power") && data);
    events++;
    last_qdbm = cJSON_GetObjectItem(data, "qdbm")->valueint;
    last_kept = cJSON_IsTrue(cJSON_GetObjectItem(data, "kept"));
    cJSON_Delete(data);
}
const char *esp_err_to_name(esp_err_t code) { return code == ESP_OK ? "ESP_OK" : "ESP_FAIL"; }
static int notifies;
void eh_agent_notify(void) { notifies++; }

/* ---- FreeRTOS mutex ---- */
static struct fake_mutex { bool held; } mutex;
SemaphoreHandle_t xSemaphoreCreateMutex(void) { return &mutex; }
BaseType_t xSemaphoreTake(SemaphoreHandle_t m, TickType_t ticks) { assert(!m->held); m->held = true; return pdTRUE; }
BaseType_t xSemaphoreGive(SemaphoreHandle_t m) { assert(m->held); m->held = false; return pdTRUE; }

/* ---- Wi-Fi driver, with ESP-IDF's documented rounding to supported steps ---- */
static bool started;
static int driver_q = -1;
esp_err_t esp_wifi_set_max_tx_power(int8_t power)
{
    if (!started) return ESP_ERR_WIFI_NOT_STARTED;
    assert(power >= 8 && power <= 84 && mutex.held); /* applied under the module lock */
    static const int steps[] = {80, 72, 66, 60, 56, 52, 44, 34, 28, 20, 8};
    for (size_t i = 0; i < sizeof(steps) / sizeof(steps[0]); i++)
        if (power >= steps[i]) { driver_q = steps[i]; break; }
    return ESP_OK;
}
esp_err_t esp_wifi_get_max_tx_power(int8_t *power)
{
    if (!started) return ESP_ERR_WIFI_NOT_STARTED;
    *power = (int8_t)driver_q;
    return ESP_OK;
}

/* ---- esp_timer: one one-shot timer, fired by the scenario ---- */
static struct fake_timer { esp_timer_cb_t cb; bool armed; uint64_t us; } timer;
static int timer_starts;
esp_err_t esp_timer_create(const esp_timer_create_args_t *args, esp_timer_handle_t *out)
{
    timer.cb = args->callback;
    *out = &timer;
    return ESP_OK;
}
esp_err_t esp_timer_start_once(esp_timer_handle_t t, uint64_t us)
{
    assert(!t->armed);
    t->armed = true;
    t->us = us;
    timer_starts++;
    return ESP_OK;
}
esp_err_t esp_timer_stop(esp_timer_handle_t t) { t->armed = false; return ESP_OK; }
static void fire(void)
{
    assert(timer.armed && timer.us == 60000000ULL);
    timer.armed = false;
    const int txq = nvs_txq, txt = nvs_txt, q = driver_q, before = notifies;
    timer.cb(NULL); /* esp_timer task: only wakes the agent */
    assert(notifies == before + 1 && nvs_txq == txq && nvs_txt == txt && driver_q == q && !events);
    eh_tx_power_service(); /* agent task */
    eh_tx_power_service(); /* nothing left to do */
}

/* ---- console output ---- */
struct eh_out { char buf[512]; size_t len; };
int eh_outf(eh_out_t *o, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(o->buf + o->len, sizeof(o->buf) - o->len, fmt, ap);
    va_end(ap);
    assert(n >= 0 && o->len + (size_t)n < sizeof(o->buf));
    o->len += (size_t)n;
    return n;
}

static char output[512];
static int run(const char *arg)
{
    eh_out_t out = {0};
    char word[32];
    char *argv[1] = {word};
    int argc = 0;
    if (arg) {
        snprintf(word, sizeof(word), "%s", arg);
        argc = 1;
    }
    int rc = eh_tx_power_cmd(argc, argv, &out);
    snprintf(output, sizeof(output), "%s", out.buf);
    return rc;
}
static void expect_output(const char *needle)
{
    if (!strstr(output, needle)) {
        fprintf(stderr, "missing \"%s\" in \"%s\"\n", needle, output);
        abort();
    }
}

static cJSON *status(void)
{
    cJSON *o = cJSON_CreateObject();
    eh_tx_power_json(o);
    return o;
}
static double field(cJSON *o, const char *key)
{
    cJSON *v = cJSON_GetObjectItem(cJSON_GetObjectItem(o, "tx_power"), key);
    return !v ? -2 : cJSON_IsNull(v) ? -1 : v->valuedouble;
}

static void boot(void)
{
    eh_tx_power_boot();
    started = true;
    eh_wifi_apply_tx_power();
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    const char *s = argv[1];
    if (!strcmp(s, "default")) {
        eh_tx_power_boot();
        eh_wifi_apply_tx_power(); /* driver stopped: nothing to do, no error */
        assert(driver_q == -1);
        started = true;
        eh_wifi_apply_tx_power();
        assert(driver_q == 34);
        cJSON *o = status();
        assert(field(o, "qdbm") == 34 && field(o, "saved") == -1 && field(o, "default") == 34);
        assert(field(o, "trial") == -2 && field(o, "rolled_back") == -2);
        cJSON_Delete(o);
        assert(run(NULL) == 0);
        expect_output("transmit power 8.5 dBm; saved: default (8.5 dBm)");
    } else if (!strcmp(s, "saved")) {
        nvs_txq = 60;
        boot();
        assert(driver_q == 60);
    } else if (!strcmp(s, "invalid")) {
        nvs_txq = 100;
        boot();
        assert(driver_q == 34);
    } else if (!strcmp(s, "usb")) {
        boot();
        assert(run("11") == 0 && nvs_txq == 44 && nvs_txt == -1 && driver_q == 44 && !timer.armed);
        expect_output("transmit power 11 dBm; saved 11 dBm");
        assert(run("default") == 0 && nvs_txq == -1 && driver_q == 34);
        assert(events == 0);
    } else if (!strcmp(s, "rounding")) {
        boot();
        assert(run("10") == 0 && nvs_txq == 40 && driver_q == 34);
        expect_output("transmit power 8.5 dBm; saved 10 dBm");
    } else if (!strcmp(s, "kept")) {
        boot();
        hub_up = true;
        assert(run("11") == 0 && nvs_txt == 44 && nvs_txq == -1 && driver_q == 44 && timer.armed);
        expect_output("trying 11 dBm, saved after 60 s");
        cJSON *o = status();
        assert(field(o, "trial") == 44 && field(o, "saved") == -1);
        cJSON_Delete(o);
        fire();
        assert(nvs_txq == 44 && nvs_txt == -1 && driver_q == 44);
        assert(events == 1 && last_qdbm == 44 && last_kept == 1);
    } else if (!strcmp(s, "dropped")) {
        boot();
        hub_up = true;
        assert(run("20") == 0 && driver_q == 80);
        eh_tx_power_on_disconnected(); /* Wi-Fi dropped, then came back before the timer */
        fire();
        assert(nvs_txq == -1 && nvs_txt == -1 && driver_q == 34);
        assert(events == 1 && last_qdbm == 80 && last_kept == 0);
        cJSON *o = status();
        assert(field(o, "rolled_back") == 80 && field(o, "trial") == -2);
        cJSON_Delete(o);
        assert(run(NULL) == 0);
        expect_output("20 dBm was not kept");
    } else if (!strcmp(s, "offline")) {
        nvs_txq = 44;
        boot();
        hub_up = true;
        assert(run("15") == 0 && driver_q == 60);
        hub_up = false;
        fire();
        assert(nvs_txq == 44 && nvs_txt == -1 && driver_q == 44 && last_kept == 0);
    } else if (!strcmp(s, "restart")) {
        nvs_txq = 44;
        nvs_txt = 80; /* the previous boot reset during a trial */
        boot();
        assert(nvs_txt == -1 && nvs_txq == 44 && driver_q == 44);
        cJSON *o = status();
        assert(field(o, "rolled_back") == 80 && field(o, "saved") == 44);
        cJSON_Delete(o);
    } else if (!strcmp(s, "trial-default")) {
        nvs_txq = 60;
        boot();
        hub_up = true;
        assert(run("default") == 0 && nvs_txt == 0 && nvs_txq == 60 && driver_q == 34);
        fire();
        assert(nvs_txq == -1 && nvs_txt == -1 && driver_q == 34 && last_qdbm == 34 && last_kept == 1);
    } else if (!strcmp(s, "replace")) {
        boot();
        hub_up = true;
        assert(run("11") == 0 && run("13") == 0 && timer_starts == 2 && nvs_txt == 52 && driver_q == 52);
        fire();
        assert(nvs_txq == 52 && events == 1);
    } else if (!strcmp(s, "late-replace")) {
        boot();
        hub_up = true;
        assert(run("11") == 0);
        timer.armed = false;
        timer.cb(NULL); /* fired, but the agent task has not run yet */
        assert(run("13") == 0 && timer.armed && nvs_txt == 52);
        eh_tx_power_service(); /* the stale expiry must not end the new trial */
        assert(events == 0 && nvs_txq == -1 && nvs_txt == 52 && driver_q == 52);
        fire();
        assert(nvs_txq == 52 && events == 1 && last_kept == 1);
    } else if (!strcmp(s, "usb-during-trial")) {
        boot();
        hub_up = true;
        assert(run("15") == 0 && timer.armed);
        hub_up = false; /* USB console while the Hub session is down */
        assert(run("11") == 0 && nvs_txq == 44 && nvs_txt == -1 && !timer.armed && driver_q == 44);
    } else if (!strcmp(s, "parse")) {
        boot();
        const char *bad[] = {"20.5", "1.9", "abc", "11dBm", "", "-5", "nan"};
        for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
            assert(run(bad[i]) == 1);
            expect_output("usage: wifi tx_power");
        }
        assert(nvs_txq == -1 && driver_q == 34);
        assert(run("2") == 0 && nvs_txq == 8);
        assert(run("8.5") == 0 && nvs_txq == 34);
        assert(run("20") == 0 && nvs_txq == 80);
    } else if (!strcmp(s, "save-failed")) {
        nvs_txq = 44;
        boot();
        hub_up = true;
        nvs_fail = true;
        assert(run("20") == 1 && driver_q == 44 && !timer.armed);
        expect_output("failed to save transmit power");
    } else if (!strcmp(s, "negative-driver")) {
        boot();
        driver_q = -3;
        assert(run(NULL) == 0);
        expect_output("transmit power -0.75 dBm");
    } else {
        assert(false);
    }
    assert(!mutex.held);
    puts("ok");
    return 0;
}
