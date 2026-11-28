import test from "node:test";
import { execFileSync } from "node:child_process";
import { mkdtempSync, mkdirSync, rmSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { join, resolve } from "node:path";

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
    const cjson = execFileSync(
      "pkg-config",
      ["--cflags", "--libs", "libcjson"],
      { encoding: "utf8" },
    )
      .trim()
      .split(/\s+/);
    const exe = join(dir, "install-test");
    execFileSync(
      "cc",
      [
        "-std=c11",
        "-D_GNU_SOURCE",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-Wno-unused-parameter",
        "-I" + dir,
        "-I" + fixture,
        "-I" + resolve("."),
        "-Iinclude",
        join(fixture, "install.c"),
        ...cjson,
        "-o",
        exe,
      ],
      { stdio: "pipe" },
    );
    for (const [scenario, description] of [
      ["valid-partition", "streams raw bytes into tail data partition, verifies SHA-256, and skips reboot"],
      ["reject-prefix", "refuses data partitions before the app end boundary (e.g. nvs)"],
      ["sha-mismatch", "rejects SHA-256 mismatch and wipes the first sector"],
      ["oversize", "rejects images larger than the target partition"],
      ["invalid-args", "rejects missing label or malformed sha256"],
    ]) {
      await t.test(description, () => execFileSync(exe, [scenario]));
    }
  } finally {
    rmSync(dir, { recursive: true, force: true });
  }
});
