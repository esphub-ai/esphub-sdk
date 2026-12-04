/* Run the real task and JSON dispatcher; fake only SDK, clock and transport. */
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#define EH_TEST_AGENT_LOGS 1
#include "fake-idf.h"
#include "src/eh_agent.c"
#include "src/eh_console.c"

struct fake_queue { unsigned cap, size, count, head; unsigned char *items; };
struct fake_semaphore { bool pending; };
struct fake_event_group { EventBits_t bits; };
static jmp_buf done;
static const char *scenario;
static esp_err_t nvs_error, net_error, write_error, boot_error, sntp_error;
static unsigned name_calls;
static char diagnostic_logs[4096];
static cJSON *diagnostic_response;
void fake_log(const char *tag, const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    if (scenario && !strcmp(scenario, "error-diagnostics")) {
        size_t used = strlen(diagnostic_logs);
        vsnprintf(diagnostic_logs + used, sizeof(diagnostic_logs) - used, fmt, args);
    }
    va_end(args);
}
static int64_t clock_us = 1000000, events_cost_us, publish_cost_us, start_cost_us, stop_cost_us;
static bool has_ip = true, config_valid = true, start_ok = true, in_isr;
static bool fail_result, fail_event, fail_hello, race_injected;
static unsigned waits, starts, stops, hellos, event_count, results, commands, isr_gives;
static unsigned transport_events, event_polls, reboot_expected_polls;
static int64_t expected_reboot;
static void (*task_entry)(void *);
static cJSON *control;
static char *pending_install;
static unsigned pending_erases, hello_installs, hello_layouts, received_events;
static const esp_partition_t partition = { .label = "app" };
static const esp_partition_t *boot_partition = &partition;
static const esp_app_desc_t descriptor = { .project_name = "native-test", .version = "1" };

static cJSON *fake_layout(void)
{
    cJSON *layout = cJSON_CreateObject();
    cJSON_AddNumberToObject(layout, "app_size_bytes", 2097152);
    return layout;
}

static bool is(const char *name) { return !strcmp(scenario, name); }
static void finish(void) { longjmp(done, 1); }
static void forever(TickType_t ticks) { assert(ticks == portMAX_DELAY); }
static void deadline(TickType_t ticks, int64_t at)
{
    /* A real RTOS rounds to ticks; never early and never > one tick late. */
    assert(ticks != portMAX_DELAY);
    int64_t delay = (int64_t)ticks * portTICK_PERIOD_MS * 1000;
    assert(delay >= at - clock_us && delay <= at - clock_us + portTICK_PERIOD_MS * 1000);
}
static void subscribed(void) { transport_events |= IOT_SUBSCRIBED; eh_agent_notify(); }
static void disconnected(void) { transport_events |= IOT_OFFLINE; eh_agent_notify(); }
static void queue_command(void)
{
    assert(!control);
    control = cJSON_Parse("{\"command\":{\"id\":\"11111111-2222-3333-4444-555555555555\",\"seq\":1,\"op\":\"echo\",\"args\":{\"value\":42}}}");
    assert(control);
    eh_agent_notify();
}
static esp_err_t echo(const cJSON *args, cJSON *data, char *err, size_t len)
{
    assert(cJSON_GetObjectItem(args, "value")->valueint == 42);
    ++commands;
    cJSON_AddNumberToObject(data, "answer", 42);
    return ESP_OK;
}
#if CONFIG_EH_LAUNCHER
static esp_err_t fake_install(const cJSON *args, cJSON *data, char *err, size_t len)
{
    cJSON_AddStringToObject(data, "kind", "app");
    cJSON_AddStringToObject(data, "command_id", eh_current_command_id());
    cJSON *layout = cJSON_AddObjectToObject(data, "layout");
    cJSON_AddNumberToObject(layout, "app_size_bytes", 2097152);
    xEventGroupSetBits(ota_transport, OTA_PAUSE);
    eh_agent_notify();
    return ESP_OK;
}
#endif

static int local_prints, log_batches;
static bool fail_console_allocation;
void *eh_malloc_large(size_t n) { return fail_console_allocation ? NULL : malloc(n); }
#if !CONFIG_EH_LAUNCHER
static unsigned tunnel_wakes, tunnel_net_downs;
static char last_tunnel_token[128], last_tunnel_path[192];
void eh_tunnel_wake(const char *token, const char *path)
{
    tunnel_wakes++;
    snprintf(last_tunnel_token, sizeof(last_tunnel_token), "%s", token ? token : "");
    snprintf(last_tunnel_path, sizeof(last_tunnel_path), "%s", path ? path : "");
}
void eh_tunnel_on_network_down(void) { tunnel_net_downs++; }
void eh_tunnel_hello_json(cJSON *obj) { (void)obj; }
#endif
static int local_console(const char *fmt, va_list args)
{
    ++local_prints;
    return vsnprintf(NULL, 0, fmt, args);
}
static vprintf_like_t sink = local_console;
vprintf_like_t esp_log_set_vprintf(vprintf_like_t fn)
{
    vprintf_like_t previous = sink;
    sink = fn;
    return previous;
}
TaskHandle_t xTaskGetCurrentTaskHandle(void) { return (TaskHandle_t)&task_entry; }
static int native_log(const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    int result = sink(fmt, args);
    va_end(args);
    return result;
}
static void set_logging(bool enabled)
{
    assert(!control);
    control = cJSON_Parse(enabled
        ? "{\"command\":{\"id\":\"11111111-2222-3333-4444-555555555551\",\"seq\":1,\"op\":\"logs.set\",\"args\":{\"enabled\":true}}}"
        : "{\"command\":{\"id\":\"11111111-2222-3333-4444-555555555552\",\"seq\":2,\"op\":\"logs.set\",\"args\":{\"enabled\":false}}}");
    eh_agent_notify();
}
bool eh_iot_publish_log(const uint8_t *bytes, size_t len, uint32_t dropped, char wire[EH_LOG_WIRE_BYTES])
{
    ++log_batches;
    if (is("console-fragments")) {
        if (log_batches == 1) {
            assert(len == EH_LOG_CHUNK_BYTES - 1 && dropped == 5);
            for (size_t i = 0; i < len; ++i) assert(bytes[i] == 'x');
        } else {
            assert(log_batches == 2 && len == 3 && !memcmp(bytes, "打", 3) && !dropped);
        }
        return true;
    }
    assert(native_log("MQTT write") == 10); // transport diagnostics never re-enter the ring
    if (log_batches == 1) {
        assert(len == 8 && !memcmp(bytes, "C:42 ms\n", len) && !dropped);
        return false; // best-effort send failed
    }
    assert(log_batches == 2 && len == EH_LOG_CHUNK_BYTES);
    assert(dropped == 8 + 19); // previous send plus bytes evicted from the full ring
    for (size_t i = 0; i < len; ++i) assert(bytes[i] == (uint8_t)('A' + ((i + 19) % 26)));
    return true;
}
static void console_scenario(unsigned step, TickType_t ticks)
{
    if (step == 0) {
        forever(ticks);
        fail_console_allocation = true;
        assert(eh_console_set(true) == ESP_ERR_NO_MEM && sink == local_console);
        fail_console_allocation = false;
        assert(native_log("local") == 5 && local_prints == 1);
        set_logging(true);
    } else if (step == 1) {
        forever(ticks);
        assert(results == 1 && native_log("C:%d", 42) == 4);
        assert(native_log(" ms\n") == 4 && local_prints == 1);
    } else if (step == 2 || step == 4) {
        deadline(ticks, clock_us + FLUSH_US);
        clock_us += FLUSH_US;
    } else if (step == 3) {
        forever(ticks);
        assert(log_batches == 1 && local_prints == 2);
        char burst[RING_BYTES + 19];
        for (size_t i = 0; i < sizeof(burst); ++i) burst[i] = 'A' + (i % 26);
        for (size_t off = 0; off < sizeof(burst); off += 128) {
            size_t amount = sizeof(burst) - off;
            if (amount > 128) amount = 128;
            assert(native_log("%.*s", (int)amount, burst + off) == (int)amount);
        }
    } else if (step == 5) {
        assert(log_batches == 2 && local_prints == 3);
        deadline(ticks, clock_us + FLUSH_US);
        // A stop command wins even if the next batch has become due.
        clock_us += FLUSH_US;
        set_logging(false);
    } else {
        forever(ticks);
        assert(results == 2 && log_batches == 2 && sink == local_console);
        assert(native_log("local") == 5 && local_prints == 4);
        finish();
    }
}

/* Called only when the real binary semaphore would block. Each callback either
 * delivers an external event, advances virtual time to a deadline, or exits. */
static void on_wait(TickType_t ticks)
{
    unsigned step = waits++;
    assert(waits < 20); /* deterministic runaway guard, in addition to runner timeout */
    if (is("offline-no-ip") || is("unconfigured")) {
        forever(ticks); assert(starts == 0); finish();
    }
    if (is("boot-ip-wake")) {
        if (step == 0) { forever(ticks); assert(starts == 0); has_ip = true; eh_agent_notify(); }
        else if (step == 1) { deadline(ticks, s_conn_start_us + CONNECT_TIMEOUT_US); subscribed(); }
        else { forever(ticks); assert(eh_connected() && hellos == 1); finish(); }
        return;
    }
    if (is("slow-enroll-clock")) {
        assert(step == 0 && starts == 1 && stops == 1 && !s_iot_started);
        assert(clock_us == 1000000 + CONNECT_TIMEOUT_US);
        deadline(ticks, s_next_connect_us); finish();
    }
    if (is("connecting-network-disconnect")) {
        if (step == 0) {
            deadline(ticks, s_conn_start_us + CONNECT_TIMEOUT_US);
            has_ip = false; eh_agent_notify();
        } else { forever(ticks); assert(stops == 1 && !s_iot_started); finish(); }
        return;
    }
    if (is("connecting-reboot")) {
        if (step == 0) {
            deadline(ticks, s_conn_start_us + CONNECT_TIMEOUT_US);
            eh_schedule_reboot(125); expected_reboot = s_reboot_at_us;
        } else { deadline(ticks, expected_reboot); clock_us = expected_reboot; }
        return;
    }
    if (is("retry-before-reboot")) {
        if (step == 0) {
            assert(starts == 1 && !s_iot_started);
            deadline(ticks, s_next_connect_us);
            eh_schedule_reboot(2000); expected_reboot = s_reboot_at_us;
        } else if (step == 1) {
            deadline(ticks, s_next_connect_us); clock_us = s_next_connect_us; start_ok = true;
        } else {
            assert(starts == 2 && s_iot_started);
            deadline(ticks, expected_reboot); clock_us = expected_reboot;
        }
        return;
    }
    if (is("connect-timeout") || is("fresh-connect-timeout")) {
        if (step == 0) {
            deadline(ticks, s_conn_start_us + CONNECT_TIMEOUT_US);
            if (is("fresh-connect-timeout")) { events_cost_us = CONNECT_TIMEOUT_US; eh_agent_notify(); }
            else clock_us = s_conn_start_us + CONNECT_TIMEOUT_US;
        } else {
            assert(stops == 1 && !s_iot_started);
            deadline(ticks, clock_us + 1000000);
            assert(s_next_connect_us == clock_us + 1000000);
            finish();
        }
        return;
    }
    if (is("reconnect-deadline")) {
        if (step == 0) {
            assert(starts == 1 && !s_iot_started);
            deadline(ticks, clock_us + 1000000);
            clock_us = s_next_connect_us; start_ok = true;
        } else {
            assert(starts == 2 && s_iot_started);
            deadline(ticks, s_conn_start_us + CONNECT_TIMEOUT_US); finish();
        }
        return;
    }
    if (is("largest-reboot") && step == 0) {
        assert(portTICK_PERIOD_MS == 1 && ticks == portMAX_DELAY - 1);
        clock_us += (int64_t)ticks * 1000;
        assert(clock_us < expected_reboot); /* saturated wait must not reboot early */
        return;
    }
    if (is("offline-reboot") || is("sub-tick-reboot") || is("largest-reboot")) {
        deadline(ticks, expected_reboot); assert(starts == 0);
        clock_us = expected_reboot; return;
    }
    /* All remaining scenarios establish their session through the real task. */
    if (step == 0) {
        deadline(ticks, s_conn_start_us + CONNECT_TIMEOUT_US);
        assert(starts == 1); subscribed(); return;
    }
    assert(hellos >= 1);
    --step;
    if (is("console-fragments")) {
        if (step == 0) {
            forever(ticks);
            assert(eh_console_set(true) == ESP_OK);
            char text[261];
            memset(text, 'x', 260);
            text[260] = 0;
            assert(native_log("%s", text) == 260); // 255 retained, 5 counted
            assert(native_log("%.*s", EH_LOG_CHUNK_BYTES - 1 - 255, text) == EH_LOG_CHUNK_BYTES - 1 - 255);
            assert(native_log("%.1s", "打") == 1);   // incomplete character at batch edge
        } else if (step == 1 || step == 2 || step == 4) {
            deadline(ticks, clock_us + FLUSH_US);
            clock_us += FLUSH_US;
        } else if (step == 3) {
            forever(ticks); // partial character alone has no polling deadline
            assert(log_batches == 1 && native_log("%s", "打" + 1) == 2);
        } else {
            forever(ticks);
            assert(log_batches == 2 && eh_console_set(false) == ESP_OK);
            finish();
        }
    } else if (is("console-capture")) {
        console_scenario(step, ticks);
    } else if (is("idle-online")) {
        forever(ticks); assert(eh_connected()); finish();
    } else if (is("hello-layout")) {
        forever(ticks); assert(eh_connected() && hello_layouts == 1); finish();
    } else if (is("queued-events")) {
        forever(ticks);
        if (step == 0) { eh_event("first", "{\"n\":1}"); eh_event("second", "{\"n\":2}"); }
        else { assert(event_count == 2); finish(); }
    } else if (is("wake-latch")) {
        forever(ticks); assert(race_injected && event_count == 1 && isr_gives == 2); finish();
    } else if (is("mqtt-command")) {
        forever(ticks);
        if (step == 0) queue_command();
        else { assert(commands == 1 && results == 1 && !s_last_receipt); finish(); }
    } else if (is("command-failure-recovery")) {
        if (step == 0) { forever(ticks); fail_result = true; queue_command(); }
        else if (step == 1) {
            assert(stops == 1 && commands == 1 && results == 1 && s_last_receipt);
            deadline(ticks, s_next_connect_us); clock_us = s_next_connect_us;
        } else if (step == 2) {
            assert(starts == 2); deadline(ticks, s_conn_start_us + CONNECT_TIMEOUT_US);
            subscribed(); queue_command();
        } else {
            forever(ticks); assert(commands == 1 && results == 2 && !s_last_receipt); finish();
        }
    } else if (is("hello-failure-recovery")) {
        assert(step == 0 && stops == 1 && !s_iot_started && !eh_connected());
        deadline(ticks, s_next_connect_us); finish();
    } else if (is("event-failure-recovery")) {
        if (step == 0) { forever(ticks); fail_event = true; eh_event("failed", "{}"); }
        else { assert(stops == 1 && !s_iot_started && event_count == 1); deadline(ticks, s_next_connect_us); finish(); }
    } else if (is("network-disconnect")) {
        if (step == 0) { forever(ticks); has_ip = false; eh_agent_notify(); }
        else { forever(ticks); assert(stops == 1 && !s_iot_started); finish(); }
    } else if (is("mqtt-disconnect")) {
        if (step == 0) { forever(ticks); disconnected(); }
        else { assert(stops == 1); deadline(ticks, s_next_connect_us); finish(); }
    } else if (is("stable-online-reset") || is("short-online-backoff")) {
        if (step == 0) {
            /* Large backoff must not cause a stable-online housekeeping timer. */
            forever(ticks); assert(s_backoff_ms == 32000);
            clock_us = s_up_since_us + (is("stable-online-reset") ? BACKOFF_RESET_US : BACKOFF_RESET_US - 1);
            stop_cost_us = 2000000; /* teardown must not turn a short session into a stable one */
            disconnected();
        } else {
            int64_t retry_us = is("stable-online-reset") ? 1000000 : 32000000;
            assert(stops == 1 && s_next_connect_us == clock_us + retry_us);
            deadline(ticks, s_next_connect_us); finish();
        }
    } else if (is("reboot-deadline")) {
        if (step == 0) { forever(ticks); eh_schedule_reboot(250); expected_reboot = s_reboot_at_us; }
        else { deadline(ticks, expected_reboot); clock_us = expected_reboot; }
    } else if (is("fresh-reboot") || is("failed-publish-reboot-priority")) {
        forever(ticks); assert(step == 0);
        publish_cost_us = 800000; eh_schedule_reboot(300); expected_reboot = s_reboot_at_us;
        reboot_expected_polls = event_polls + 1;
        fail_event = is("failed-publish-reboot-priority"); eh_event("slow-publish", "{}");
#if CONFIG_EH_LAUNCHER
    } else if (is("ota-pause-resume") || is("ota-paused-reboot")) {
        if (step == 0) {
            forever(ticks); xEventGroupSetBits(ota_transport, OTA_PAUSE); eh_agent_notify();
            if (is("ota-paused-reboot")) { eh_schedule_reboot(300); expected_reboot = s_reboot_at_us; }
        } else if (step == 1) {
            assert(stops == 1 && (xEventGroupGetBits(ota_transport) & MQTT_STOPPED));
            if (is("ota-paused-reboot")) { deadline(ticks, expected_reboot); clock_us = expected_reboot; }
            else { forever(ticks); eh_resume_mqtt(); }
        } else if (step == 2) {
            assert(starts == 2); deadline(ticks, s_conn_start_us + CONNECT_TIMEOUT_US); subscribed();
        } else { forever(ticks); assert(eh_connected() && hellos == 2); finish(); }
    } else if (is("ota-result-wake")) {
        forever(ticks);
        if (step == 0) {
            pending_install = strdup("{\"t\":\"event\",\"name\":\"install.done\",\"data\":{\"command_id\":\"11111111-2222-3333-4444-555555555555\",\"kind\":\"app\"}}");
            eh_install_result_ready();
        } else { assert(hello_installs == 1 && hellos == 2 && pending_erases == 1 && eh_connected()); finish(); }
    } else if (is("ota-install-received")) {
        if (step == 0) {
            forever(ticks);
            assert(!control);
            control = cJSON_Parse("{\"command\":{\"id\":\"11111111-2222-3333-4444-555555555555\",\"seq\":1,\"op\":\"install\",\"args\":{\"kind\":\"app\"}}}");
            assert(control);
            eh_agent_notify();
        } else {
            forever(ticks);
            assert(received_events == 1 && results == 0 && stops == 1 &&
                   (xEventGroupGetBits(ota_transport) & MQTT_STOPPED));
            finish();
        }
#endif
    } else { fprintf(stderr, "unknown scenario: %s\n", scenario); abort(); }
}

BaseType_t xPortInIsrContext(void) { return in_isr; }
SemaphoreHandle_t xSemaphoreCreateBinary(void) { return calloc(1, sizeof(struct fake_semaphore)); }
void vSemaphoreDelete(SemaphoreHandle_t s) { free(s); }
BaseType_t xSemaphoreGive(SemaphoreHandle_t s) { s->pending = true; return pdTRUE; }
BaseType_t xSemaphoreGiveFromISR(SemaphoreHandle_t s, BaseType_t *higher)
{ ++isr_gives; *higher = pdFALSE; return xSemaphoreGive(s); }
BaseType_t xSemaphoreTake(SemaphoreHandle_t s, TickType_t ticks)
{
    assert(s == s_wake);
    /* Producer runs in the state-check/sleep gap, with repeated ISR notifications
     * coalescing into one latched token. Task must recheck and drain its queue. */
    if (is("wake-latch") && s_mqtt_up && !race_injected) {
        race_injected = true; in_isr = true;
        eh_event("race", "{}"); eh_agent_notify(); in_isr = false;
    }
    if (s->pending) { s->pending = false; return pdTRUE; }
    on_wait(ticks);
    if (s->pending) { s->pending = false; return pdTRUE; }
    return pdFALSE;
}
QueueHandle_t xQueueCreate(UBaseType_t capacity, UBaseType_t size)
{
    QueueHandle_t q = calloc(1, sizeof(*q)); assert(q);
    q->cap = capacity; q->size = size; q->items = calloc(capacity, size); assert(q->items); return q;
}
BaseType_t xQueueSend(QueueHandle_t q, const void *item, TickType_t ticks)
{
    assert(ticks == 0); if (q->count == q->cap) return pdFALSE;
    memcpy(q->items + ((q->head + q->count++) % q->cap) * q->size, item, q->size); return pdTRUE;
}
BaseType_t xQueueReceive(QueueHandle_t q, void *item, TickType_t ticks)
{
    assert(ticks == 0); if (!q->count) return pdFALSE;
    memcpy(item, q->items + q->head * q->size, q->size);
    q->head = (q->head + 1) % q->cap; --q->count; return pdTRUE;
}
void vQueueDelete(QueueHandle_t q) { free(q->items); free(q); }
BaseType_t xTaskCreate(void (*fn)(void *), const char *name, uint32_t stack, void *arg, UBaseType_t prio, void *handle)
{ if (!strcmp(name, "eh_agent")) { assert(!task_entry); task_entry = fn; } return pdPASS; }
void vTaskDelay(TickType_t ticks) { clock_us += (int64_t)ticks * portTICK_PERIOD_MS * 1000; }
void vTaskDelete(void *task) { if (!is("error-diagnostics")) abort(); }
EventGroupHandle_t xEventGroupCreate(void) { return calloc(1, sizeof(struct fake_event_group)); }
void vEventGroupDelete(EventGroupHandle_t g) { free(g); }
EventBits_t xEventGroupGetBits(EventGroupHandle_t g) { return g->bits; }
EventBits_t xEventGroupSetBits(EventGroupHandle_t g, EventBits_t bits) { return g->bits |= bits; }
EventBits_t xEventGroupClearBits(EventGroupHandle_t g, EventBits_t bits)
{ EventBits_t old = g->bits; g->bits &= ~bits; return old; }
EventBits_t xEventGroupWaitBits(EventGroupHandle_t g, EventBits_t bits, BaseType_t clear, BaseType_t all, TickType_t ticks)
{ assert((g->bits & bits) == bits); EventBits_t old = g->bits; if (clear) g->bits &= ~bits; return old; }

bool eh_iot_start(const char *boot_id, const char *hub, const char *token)
{ assert(*boot_id && !strcmp(hub, "hub.test") && !strcmp(token, "token")); ++starts; clock_us += start_cost_us; start_cost_us = 0; return start_ok; }
void eh_iot_stop(void) { ++stops; clock_us += stop_cost_us; stop_cost_us = 0; }
unsigned eh_iot_events(void)
{
    ++event_polls; clock_us += events_cost_us; events_cost_us = 0;
    unsigned events = transport_events; transport_events = 0; return events;
}
cJSON *eh_iot_control(void) { cJSON *frame = control; control = NULL; return frame; }
bool eh_iot_publish(cJSON *frame, bool confirm)
{
    const char *type = cJSON_GetStringValue(cJSON_GetObjectItem(frame, "t")); assert(type);
    if (is("error-diagnostics")) {
        assert(confirm && !strcmp(type, "res") && !diagnostic_response);
        diagnostic_response = cJSON_Duplicate(frame, true);
        return true;
    }
    clock_us += publish_cost_us; publish_cost_us = 0;
    if (!strcmp(type, "hello")) {
        ++hellos; assert(confirm);
        const cJSON *fw = cJSON_GetObjectItem(frame, "fw");
        assert(fw && strlen(cJSON_GetStringValue(cJSON_GetObjectItem(fw, "sha256"))) == 64);
        assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(frame, "partition")), "app"));
        const cJSON *layout = cJSON_GetObjectItem(frame, "layout");
        if (layout) {
            assert(cJSON_GetObjectItem(layout, "app_size_bytes")->valueint == 2097152);
            ++hello_layouts;
        }
        const cJSON *install = cJSON_GetObjectItem(frame, "install");
        if (install) {
            assert(cJSON_IsTrue(cJSON_GetObjectItem(install, "ok")));
            assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(install, "command_id")),
                           "11111111-2222-3333-4444-555555555555"));
            ++hello_installs;
        }
        if (fail_hello) { fail_hello = false; return false; }
    }
    else if (!strcmp(type, "res")) {
        ++results; assert(confirm && cJSON_IsTrue(cJSON_GetObjectItem(frame, "ok")));
        const cJSON *data = cJSON_GetObjectItem(frame, "data");
        if (is("console-capture"))
            assert(cJSON_IsTrue(cJSON_GetObjectItem(data, "enabled")) == (results == 1));
        else
            assert(cJSON_GetObjectItem(data, "answer")->valueint == 42);
        if (fail_result) { fail_result = false; return false; }
    } else if (!strcmp(type, "event")) {
        const char *name = cJSON_GetStringValue(cJSON_GetObjectItem(frame, "name")); assert(name);
        if (!strcmp(name, "install.received")) {
            ++received_events;
            assert(confirm && stops == 0);
            const cJSON *data = cJSON_GetObjectItem(frame, "data");
            assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(data, "kind")), "app"));
            assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(data, "command_id")),
                           "11111111-2222-3333-4444-555555555555"));
            assert(cJSON_GetObjectItem(cJSON_GetObjectItem(data, "layout"), "app_size_bytes")->valueint == 2097152);
        }
        else {
            ++event_count; assert(!confirm);
            if (is("queued-events")) {
                assert(!strcmp(name, event_count == 1 ? "first" : "second"));
                assert(cJSON_GetObjectItem(cJSON_GetObjectItem(frame, "data"), "n")->valueint == (int)event_count);
            }
            if (fail_event) { fail_event = false; return false; }
        }
    } else abort();
    return true;
}

int64_t esp_timer_get_time(void) { return clock_us; }
uint32_t esp_random(void) { return 20; } /* exactly 100% reconnect jitter */
void esp_restart(void)
{
    assert(expected_reboot && clock_us >= expected_reboot);
    if (is("fresh-reboot") || is("failed-publish-reboot-priority")) {
        assert(event_polls == reboot_expected_polls);
        assert(stops == 0); /* due reboot takes priority over failed-publish recovery */
    }
    longjmp(done, 2);
}
size_t strlcpy(char *dst, const char *src, size_t n)
{ size_t len = strlen(src); if (n) { size_t copy = len < n - 1 ? len : n - 1; memcpy(dst, src, copy); dst[copy] = 0; } return len; }
/* Deliberately no Launcher definition: any name-table dependency fails linking. */
#if !CONFIG_EH_LAUNCHER
const char *esp_err_to_name(esp_err_t e)
{
    ++name_calls;
    return e == ESP_FAIL ? "ESP_FAIL" : e == ESP_ERR_NOT_FOUND ? "ESP_ERR_NOT_FOUND" : "UNKNOWN ERROR";
}
#endif
esp_err_t eh_nvs_init(void) { return nvs_error; }
esp_err_t eh_nvs_get_str(const char *key, char *buf, size_t len)
{ if (!config_valid) return ESP_ERR_NOT_FOUND; strlcpy(buf, !strcmp(key, "hub") ? "hub.test" : "token", len); return ESP_OK; }
char *eh_nvs_get_str_alloc(const char *key) { return pending_install ? strdup(pending_install) : NULL; }
esp_err_t eh_nvs_set_str(const char *key, const char *value) { return write_error; }
esp_err_t eh_nvs_set_u8(const char *key, uint8_t value) { return write_error; }
esp_err_t eh_nvs_erase(const char *key)
{ if (!strcmp(key, EH_KEY_PENDING)) { ++pending_erases; free(pending_install); pending_install = NULL; } return ESP_OK; }
bool eh_hub_host_valid(const char *hub) { return !strcmp(hub, "hub.test"); }
bool eh_net_has_ip(void) { return has_ip; }
esp_err_t eh_net_start(void) { return net_error; }
void eh_wifi_learn(void) { }
void eh_tx_power_boot(void) { }
void eh_tx_power_service(void) { }
void eh_tx_power_json(cJSON *obj) { }
void eh_registry_builtin_cmds(void) { }
bool eh_ble_address(char out[18]) { return false; }
const esp_partition_t *eh_bootloader_partition(void) { return &partition; }
const esp_partition_t *esp_ota_get_running_partition(void) { return &partition; }
const esp_partition_t *esp_ota_get_boot_partition(void) { return boot_partition; }
const esp_partition_t *esp_partition_find_first(int type, int subtype, const char *label) { return &partition; }
esp_err_t esp_ota_set_boot_partition(const esp_partition_t *p) { return boot_error; }
const esp_app_desc_t *esp_app_get_description(void) { return &descriptor; }
esp_err_t esp_ota_get_partition_description(const esp_partition_t *p, esp_app_desc_t *desc) { *desc = descriptor; return ESP_OK; }
esp_err_t esp_read_mac(uint8_t *mac, esp_mac_type_t type) { memset(mac, 0, 6); return ESP_OK; }
uint32_t esp_get_free_heap_size(void) { return 100000; }
size_t heap_caps_get_free_size(unsigned caps) { return 100000; }
size_t heap_caps_get_largest_free_block(unsigned caps) { return 100000; }
esp_err_t esp_http_client_set_header(esp_http_client_handle_t c, const char *key, const char *value) { return ESP_OK; }
esp_err_t esp_netif_sntp_init(const esp_sntp_config_t *config) { return sntp_error; }
const char *eh_reset_reason_str(void) { return "host"; }
const char *eh_ota_state_str(const esp_partition_t *p) { return "valid"; }
void eh_hex(const uint8_t *in, size_t n, char *out) { memset(out, '0', n * 2); out[n * 2] = 0; }
void eh_net_info(cJSON *obj) { }
cJSON *eh_partitions_json(void) { return cJSON_CreateArray(); }
int eh_cmd_run(const char *name, const cJSON *argv, char **out) { return -1000; }

static void test_error_diagnostics(void)
{
    const esp_err_t errors[] = { ESP_FAIL, ESP_ERR_NOT_FOUND, 0x7abc };
    for (size_t i = 0; i < sizeof(errors) / sizeof(errors[0]); ++i) {
        esp_err_t error = errors[i];
        char code[64], expected[192], err[192] = "";
#if CONFIG_EH_LAUNCHER
        snprintf(code, sizeof(code), "0x%x", (unsigned)error);
#else
        snprintf(code, sizeof(code), "%s", i == 0 ? "ESP_FAIL" : i == 1 ? "ESP_ERR_NOT_FOUND" : "UNKNOWN ERROR");
#endif
        cJSON *args = cJSON_CreateObject(), *data = cJSON_CreateObject();
#if CONFIG_EH_LAUNCHER
        cJSON_AddStringToObject(args, "target", "app");
        boot_error = error;
        assert(op_reboot(args, data, err, sizeof(err)) == error);
        snprintf(expected, sizeof(expected), "no bootable app image: %s", code);
        assert(!strcmp(err, expected));
        boot_error = ESP_OK;
#endif
        cJSON_Delete(args);
        args = cJSON_Parse("{\"target\":\"bootloader\"}");
        write_error = error;
        assert(op_reboot(args, data, err, sizeof(err)) == error);
        snprintf(expected, sizeof(expected), "cannot enter bootloader: %s", code);
        assert(!strcmp(err, expected));
        cJSON_Delete(args);
        cJSON_Delete(data);
        cJSON *request = cJSON_Parse("{\"id\":\"diagnostic-test\",\"op\":\"provision.reset\",\"args\":{}}");
        handle_req(request);
        cJSON_Delete(request);
        snprintf(expected, sizeof(expected), "reset failed: %s", code);
        assert(diagnostic_response && cJSON_GetArraySize(diagnostic_response) == 4);
        assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(diagnostic_response, "id")), "diagnostic-test"));
        assert(cJSON_IsFalse(cJSON_GetObjectItem(diagnostic_response, "ok")));
        assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(diagnostic_response, "error")), expected));
        cJSON_Delete(diagnostic_response); diagnostic_response = NULL;
        write_error = ESP_OK;

        s_started = false; nvs_error = error; diagnostic_logs[0] = 0;
        assert(eh_agent_start() == error);
        assert(!s_started && !s_wake);
#if CONFIG_EH_LAUNCHER
        assert(!ota_transport);
#endif
        snprintf(expected, sizeof(expected), "nvs init: %s", code);
        assert(strstr(diagnostic_logs, expected));
        task_entry = NULL;
        nvs_error = ESP_OK; net_error = error; diagnostic_logs[0] = 0;
        assert(eh_agent_start() == ESP_OK);
        snprintf(expected, sizeof(expected), "network start: %s", code);
        assert(strstr(diagnostic_logs, expected));
        net_error = ESP_OK;
        /* Tear down synthetic start between iterations so LSan verifies zero leaks. */
        vQueueDelete(s_txq); s_txq = NULL;
        vQueueDelete(s_message_rx); s_message_rx = NULL;
        vSemaphoreDelete(s_wake); s_wake = NULL;
#if CONFIG_EH_LAUNCHER
        vEventGroupDelete(ota_transport); ota_transport = NULL;
#endif
        s_started = false; task_entry = NULL;
#if CONFIG_EH_LAUNCHER
        sntp_error = error; diagnostic_logs[0] = 0;
        sntp_task(NULL);
        snprintf(expected, sizeof(expected), "SNTP start failed: %s", code);
        assert(!strcmp(diagnostic_logs, expected));
#endif
    }
#if CONFIG_EH_LAUNCHER
    assert(name_calls == 0);
#else
    assert(name_calls == 12);
#endif
}

static size_t cjson_live_allocs;
static void *poison_cjson_malloc(size_t n)
{
    size_t hdr = sizeof(max_align_t);
    unsigned char *raw = malloc(hdr + n);
    assert(raw);
    memcpy(raw, &n, sizeof(n));
    ++cjson_live_allocs;
    return raw + hdr;
}
static void poison_cjson_free(void *ptr)
{
    if (!ptr) return;
    size_t hdr = sizeof(max_align_t), n = 0;
    unsigned char *raw = (unsigned char *)ptr - hdr;
    memcpy(&n, raw, sizeof(n));
    memset(ptr, 0x5A, n);
    assert(cjson_live_allocs > 0);
    --cjson_live_allocs;
    free(raw);
}

static void test_pending_install_target(void)
{
    cJSON_Hooks hooks = { .malloc_fn = poison_cjson_malloc, .free_fn = poison_cjson_free };
    cJSON_InitHooks(&hooks);

    bool has_pending = false, defer_reboot = false;

    /* Target matches running partition: must stay ok even when freed cJSON memory is poisoned. */
    pending_install = strdup("{\"t\":\"event\",\"name\":\"install.done\",\"target\":\"app\","
                             "\"data\":{\"command_id\":\"11111111-2222-3333-4444-555555555555\",\"kind\":\"app\"}}");
    cJSON *data = pending_install_json(&has_pending, &defer_reboot);
    assert(data && has_pending && !defer_reboot);
    assert(cJSON_IsTrue(cJSON_GetObjectItem(data, "ok")));
    assert(!cJSON_GetObjectItem(data, "error"));
    cJSON_Delete(data);
    free(pending_install);
    pending_install = NULL;
    assert(cjson_live_allocs == 0);

    /* Target mismatches running partition: reports failure without leaking frame. */
    pending_install = strdup("{\"t\":\"event\",\"name\":\"install.done\",\"target\":\"ota_0\","
                             "\"data\":{\"command_id\":\"11111111-2222-3333-4444-555555555555\",\"kind\":\"app\"}}");
    data = pending_install_json(&has_pending, &defer_reboot);
    assert(data && has_pending && !defer_reboot);
    assert(cJSON_IsFalse(cJSON_GetObjectItem(data, "ok")));
    assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(data, "error")),
                   "Boot selection did not take effect"));
    cJSON_Delete(data);
    free(pending_install);
    pending_install = NULL;
    assert(cjson_live_allocs == 0);

#if CONFIG_EH_LAUNCHER
    /* Launcher with boot partition matching target: defers reboot and frees both data and frame. */
    static const esp_partition_t target_part = { .label = "ota_0" };
    boot_partition = &target_part;
    s_reboot_at_us = 0;
    pending_install = strdup("{\"t\":\"event\",\"name\":\"install.done\",\"target\":\"ota_0\","
                             "\"data\":{\"command_id\":\"11111111-2222-3333-4444-555555555555\",\"kind\":\"app\"}}");
    data = pending_install_json(&has_pending, &defer_reboot);
    assert(!data && !has_pending && defer_reboot && s_reboot_at_us > clock_us);
    boot_partition = &partition;
    s_reboot_at_us = 0;
    free(pending_install);
    pending_install = NULL;
    assert(cjson_live_allocs == 0);
#endif

    cJSON_InitHooks(NULL);
}

int main(int argc, char **argv)
{
    assert(argc == 2); scenario = argv[1];
    if (is("error-diagnostics")) { test_error_diagnostics(); return 0; }
    if (is("pending-install-target")) { test_pending_install_target(); return 0; }
    if (is("offline-no-ip") || is("boot-ip-wake") || is("offline-reboot") ||
        is("sub-tick-reboot") || is("largest-reboot")) has_ip = false;
    if (is("unconfigured")) config_valid = false;
    if (is("reconnect-deadline") || is("retry-before-reboot")) start_ok = false;
    if (is("slow-enroll-clock")) start_cost_us = CONNECT_TIMEOUT_US;
    if (is("hello-failure-recovery")) fail_hello = true;
    if (is("hello-layout")) eh_set_layout_provider(fake_layout);
    /* A producer may notify before start; this must be harmless. */
    eh_agent_notify();
    assert(eh_agent_start() == ESP_OK && task_entry);
    assert(eh_op_register("echo", echo) == ESP_OK);
#if CONFIG_EH_LAUNCHER
    assert(eh_op_register("install", fake_install) == ESP_OK);
#endif
    if (is("stable-online-reset") || is("short-online-backoff")) s_backoff_ms = 32000;
    if (is("offline-reboot") || is("sub-tick-reboot") || is("largest-reboot")) {
        eh_schedule_reboot(is("largest-reboot") ? UINT32_MAX : is("sub-tick-reboot") ? 1 : 125);
        expected_reboot = s_reboot_at_us;
        if (is("sub-tick-reboot")) clock_us += 999;
    }
    int result = setjmp(done);
    if (!result) { task_entry(NULL); abort(); }
    bool reboot_case = is("reboot-deadline") || is("fresh-reboot") || is("offline-reboot") ||
                       is("ota-paused-reboot") || is("connecting-reboot") || is("retry-before-reboot") ||
                       is("sub-tick-reboot") || is("largest-reboot") || is("failed-publish-reboot-priority");
    assert(result == (reboot_case ? 2 : 1));
    printf("%s: ok\n", scenario);
    return 0;
}
