import test from "node:test";
import { mkdtempSync, mkdirSync, rmSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { join, resolve } from "node:path";
import { compileC, runTestBinary } from "./cc.js";

test("native partition OTA install validates bounds, streams raw bytes, verifies SHA-256, and does not reboot", async (t) => {
  const dir = mkdtempSync(join(tmpdir(), "esphub-install-"));
  const fixture = resolve("tests/fixtures/install-partition");
  try {
    for (const name of [
      "freertos/FreeRTOS.h",
      "freertos/task.h",
      "esp_log.h",
      "esp_ota_ops.h",
      "esp_partition.h",
      "esp_http_client.h",
      "esp_crt_bundle.h",
      "esp_app_format.h",
      "esp_app_desc.h",
      "psa/crypto.h",
      "sdkconfig.h",
      "esp_err.h",
    ]) {
      const path = join(dir, name);
      mkdirSync(resolve(path, ".."), { recursive: true });
      writeFileSync(path, '#pragma once\n#include "fake-idf.h"\n');
    }
    const exe = join(dir, "install-test");
    compileC([join(fixture, "install.c"), "-o", exe], {
      extra: [
        "-D_GNU_SOURCE",
        "-I" + dir,
        "-I" + fixture,
        "-I" + resolve("."),
        "-Iinclude",
      ],
    });
    for (const [scenario, description] of [
      ["valid-partition", "streams raw bytes into tail data partition, verifies SHA-256, and skips reboot"],
      ["reject-prefix", "refuses data partitions before the app end boundary (e.g. nvs)"],
      ["sha-mismatch", "rejects SHA-256 mismatch and wipes the first sector"],
      ["oversize", "rejects images larger than the target partition"],
      ["invalid-args", "rejects missing label or malformed sha256"],
    ]) {
      await t.test(description, () => runTestBinary(exe, [scenario]));
    }
  } finally {
    rmSync(dir, { recursive: true, force: true });
  }
});
