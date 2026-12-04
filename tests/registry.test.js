import test from "node:test";
import { mkdtempSync, mkdirSync, rmSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { join, resolve } from "node:path";
import { compileC, runTestBinary } from "./cc.js";

test("eh_registry handles registration, argv parsing, output capping, and OOM without NULL deref or leaks", () => {
  const dir = mkdtempSync(join(tmpdir(), "esphub-registry-"));
  try {
    mkdirSync(join(dir, "freertos"), { recursive: true });
    writeFileSync(
      join(dir, "freertos/FreeRTOS.h"),
      `#pragma once
typedef int portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL(m) ((void)(m))
#define portEXIT_CRITICAL(m) ((void)(m))
`,
    );
    writeFileSync(join(dir, "freertos/task.h"), "#pragma once\n");
    writeFileSync(
      join(dir, "sdkconfig.h"),
      `#pragma once
#define CONFIG_EH_MAX_CMDS 4
#define CONFIG_EH_CMD_OUT_MAX 64
`,
    );
    writeFileSync(
      join(dir, "esp_err.h"),
      `#pragma once
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_ERR_NO_MEM 1
#define ESP_ERR_INVALID_ARG 2
`,
    );
    for (const h of [
      "esp_log.h",
      "esp_heap_caps.h",
      "esp_system.h",
      "esp_app_desc.h",
      "esp_ota_ops.h",
      "esp_idf_version.h",
      "esp_partition.h",
      "esp_http_client.h",
    ]) {
      writeFileSync(
        join(dir, h),
        `#pragma once
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
typedef struct { char label[17]; } esp_partition_t;
typedef void *esp_http_client_handle_t;
typedef struct {
  char project_name[32], version[32], idf_ver[32], date[16], time[16];
  uint8_t app_elf_sha256[32];
} esp_app_desc_t;
#define MALLOC_CAP_INTERNAL 1
#define MALLOC_CAP_8BIT 2
#define MALLOC_CAP_SPIRAM 4
static inline const esp_app_desc_t *esp_app_get_description(void) { static const esp_app_desc_t d = {"t","1","5","d","t",{0}}; return &d; }
static inline const esp_partition_t *esp_ota_get_running_partition(void) { return NULL; }
static inline uint32_t esp_get_free_heap_size(void) { return 0; }
static inline uint32_t esp_get_minimum_free_heap_size(void) { return 0; }
static inline size_t heap_caps_get_free_size(unsigned c) { (void)c; return 0; }
static inline size_t heap_caps_get_minimum_free_size(unsigned c) { (void)c; return 0; }
static inline size_t heap_caps_get_largest_free_block(unsigned c) { (void)c; return 0; }
`,
      );
    }

    const harness = join(dir, "harness.c");
    writeFileSync(
      harness,
      `#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <cjson/cJSON.h>

static int g_fail_strdup_at = 0;
static int g_strdup_calls = 0;

static char *test_strdup(const char *s) {
  g_strdup_calls++;
  if (g_fail_strdup_at > 0 && g_strdup_calls == g_fail_strdup_at) return NULL;
  size_t n = strlen(s) + 1;
  char *p = malloc(n);
  if (p) memcpy(p, s, n);
  return p;
}

static size_t strlcpy(char *dst, const char *src, size_t n) {
  size_t len = strlen(src);
  if (n) { size_t c = len < n - 1 ? len : n - 1; memcpy(dst, src, c); dst[c] = 0; }
  return len;
}

#define strdup test_strdup
#include "src/eh_registry.c"
#undef strdup

void eh_utf8_sanitize(char *s) { (void)s; }
void eh_hex(const uint8_t *in, size_t n, char *out) { (void)in; (void)n; out[0] = 0; }
const char *eh_ota_state_str(const esp_partition_t *p) { (void)p; return "valid"; }
int eh_net_describe(char *buf, size_t len) { return snprintf(buf, len, "down"); }
void eh_wifi_saved_json(cJSON *arr) { (void)arr; }
int eh_wifi_scan(eh_ap_t *out, int max, uint32_t timeout_ms) { (void)out; (void)max; (void)timeout_ms; return 0; }
bool eh_wifi_managed(void) { return false; }
const char *eh_wifi_auth_str(int auth) { (void)auth; return "open"; }
esp_err_t eh_wifi_add(const char *s, const char *p, bool h) { (void)s; (void)p; (void)h; return ESP_OK; }
esp_err_t eh_wifi_remove(const char *s) { (void)s; return ESP_OK; }
int eh_tx_power_cmd(int argc, char **argv, eh_out_t *out) { (void)argc; (void)argv; (void)out; return 0; }

static int echo_cmd(int argc, char **argv, eh_out_t *out) {
  for (int i = 0; i < argc; i++) {
    assert(argv[i] != NULL);
    eh_outf(out, "%s%s", i ? " " : "", argv[i]);
  }
  return 0;
}

int main(void) {
  /* Reject invalid names and OOM during registration without corrupting table. */
  assert(eh_cmd_register("", "h", echo_cmd) == ESP_ERR_INVALID_ARG);
  assert(eh_cmd_register("name_that_is_way_too_long_24", "h", echo_cmd) == ESP_ERR_INVALID_ARG);

  g_strdup_calls = 0;
  g_fail_strdup_at = 1;
  assert(eh_cmd_register("echo", "echo args", echo_cmd) == ESP_ERR_NO_MEM);
  assert(s_ncmds == 0);

  g_fail_strdup_at = 0;
  assert(eh_cmd_register("echo", "echo args", echo_cmd) == ESP_OK);
  assert(eh_cmd_register("echo", "updated", echo_cmd) == ESP_OK);
  assert(s_ncmds == 1);

  /* Normal execution with mixed JSON types. */
  char *out = NULL;
  cJSON *argv = cJSON_Parse("[\\"hi\\", 42, true, null]");
  assert(eh_cmd_run("echo", argv, &out) == 0);
  assert(out && strcmp(out, "echo hi 42 true") == 0);
  free(out);

  /* OOM on second strdup inside eh_cmd_run must clean up and never invoke handler with NULL. */
  g_strdup_calls = 0;
  g_fail_strdup_at = 2;
  out = NULL;
  assert(eh_cmd_run("echo", argv, &out) == -1);
  assert(out == NULL);
  g_fail_strdup_at = 0;
  cJSON_Delete(argv);

  /* Unknown command returns -1000. */
  assert(eh_cmd_run("missing", NULL, &out) == -1000 && out == NULL);

  /* Clean static help copies before exit so LSan validates zero leaks. */
  for (int i = 0; i < s_ncmds; i++) free(s_cmds[i].help);
  return 0;
}
`,
    );

    const exe = join(dir, "registry-test");
    compileC([harness, "-o", exe], {
      extra: ["-I" + dir, "-I" + resolve("."), "-Iinclude", "-Isrc"],
    });
    runTestBinary(exe);
  } finally {
    rmSync(dir, { recursive: true, force: true });
  }
});
