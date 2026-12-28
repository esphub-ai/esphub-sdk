import test from "node:test";
import { mkdtempSync, mkdirSync, writeFileSync, rmSync } from "node:fs";
import { tmpdir } from "node:os";
import { join, resolve } from "node:path";
import { compileC, runTestBinary } from "./cc.js";

const scenarios = [
  "error-diagnostics",
  "pending-install-target",
  "idle-online",
  "hello-layout",
  "console-capture",
  "console-fragments",
  "offline-no-ip",
  "unconfigured",
  "boot-ip-wake",
  "queued-events",
  "wake-latch",
  "mqtt-command",
  "command-failure-recovery",
  "event-failure-recovery",
  "hello-failure-recovery",
  "mqtt-disconnect",
  "network-disconnect",
  "connecting-network-disconnect",
  "reconnect-deadline",
  "retry-before-reboot",
  "connecting-reboot",
  "connect-timeout",
  "fresh-connect-timeout",
  "slow-enroll-clock",
  "stable-online-reset",
  "short-online-backoff",
  "reboot-deadline",
  "offline-reboot",
  "fresh-reboot",
  "sub-tick-reboot",
  "failed-publish-reboot-priority",
];

for (const ota of [false, true]) {
  test(`native agent event loop (OTA ${ota ? "enabled" : "disabled"})`, async (t) => {
    const dir = mkdtempSync(join(tmpdir(), "esphub-agent-"));
    const fixture = resolve("tests/fixtures/agent-events");
    try {
      // Forward SDK include names to one small fake boundary; the production
      // agent, public headers, cJSON parser and dispatcher remain unchanged.
      for (const name of [
        "freertos/FreeRTOS.h",
        "freertos/task.h",
        "freertos/queue.h",
        "freertos/semphr.h",
        "freertos/event_groups.h",
        "esp_log.h",
        "esp_timer.h",
        "esp_random.h",
        "esp_system.h",
        "esp_mac.h",
        "esp_app_desc.h",
        "esp_idf_version.h",
        "esp_ota_ops.h",
        "esp_heap_caps.h",
        "esp_err.h",
        "esp_partition.h",
        "esp_http_client.h",
        "esp_event.h",
        "esp_netif.h",
        "esp_wifi.h",
        "esp_check.h",
        "sdkconfig.h",
      ]) {
        const path = join(dir, name);
        mkdirSync(resolve(path, ".."), { recursive: true });
        writeFileSync(path, '#pragma once\n#include "fake-idf.h"\n');
      }
      const flags = [
        "-D_GNU_SOURCE",
        `-DCONFIG_EH_LAUNCHER=${Number(ota)}`,
        "-I" + dir,
        "-I" + fixture,
        "-I" + resolve("."),
        "-Iinclude",
      ];
      const exe = join(dir, "agent-test");
      compileC([join(fixture, "agent.c"), "-o", exe], { extra: flags });
      const cases = ota
        ? [
            ...scenarios,
            "ota-pause-resume",
            "ota-paused-reboot",
            "ota-result-wake",
            "ota-install-received",
          ]
        : scenarios;
      for (const name of cases) {
        await t.test(name, () => {
          // One fresh process per scenario resets production statics naturally.
          // Virtual time and setjmp stop the infinite task, never wall-clock sleeps.
          runTestBinary(exe, [name]);
        });
      }
      if (!ota) {
        await t.test(
          "largest reboot saturates finite ticks without rebooting early",
          () => {
            const fine = join(dir, "agent-1ms-test");
            compileC([join(fixture, "agent.c"), "-o", fine], {
              extra: [
                ...flags,
                "-DconfigTICK_RATE_HZ=1000",
                "-DportTICK_PERIOD_MS=1",
              ],
            });
            runTestBinary(fine, ["largest-reboot"]);
          },
        );
        await t.test("actual network loss callbacks notify the agent", () => {
          const net = join(dir, "network-test");
          compileC([join(fixture, "net.c"), "-o", net], { extra: flags });
          runTestBinary(net);
        });
        await t.test("Ethernet-only firmware observes link changes without Wi-Fi", () => {
          const net = join(dir, "ethernet-test");
          compileC([join(fixture, "net.c"), "-o", net], {
            extra: [...flags, "-DCONFIG_EH_NET_ETHERNET_ONLY=1"],
          });
          runTestBinary(net);
        });
      }
    } finally {
      rmSync(dir, { recursive: true, force: true });
    }
  });
}
