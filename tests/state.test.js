import test from "node:test";
import { mkdtempSync, rmSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { compileC, runTestBinary } from "./cc.js";

test("Device State over authenticated HTTPS", async (t) => {
  const dir = mkdtempSync(join(tmpdir(), "esphub-state-"));
  try {
    for (const name of ["esp_err.h", "esp_partition.h", "esp_http_client.h", "esp_crt_bundle.h"])
      writeFileSync(join(dir, name), '#include "fake-idf.h"\n');
    const exe = join(dir, "state-test");
    compileC(["src/eh_state.c", "examples/device_state.c", "tests/fixtures/state/state.c", "-o", exe], {
      extra: ["-I" + dir, "-Itests/fixtures/state", "-Iinclude"],
    });
    for (const [scenario, description] of [
      ["buffers", "distinguish absent, empty, binary and insufficient capacity"],
      ["stream", "transfer exactly 1 MiB with short writes and fragmented chunked reads"],
      ["invalid", "reject oversize, invalid and unconfigured calls before opening HTTPS"],
      ["interrupted", "abort and clean up on callback, connection, length or framing errors"],
      ["response", "reject redirects, unauthorized responses and invalid metadata"],
    ]) await t.test(description, () => runTestBinary(exe, [scenario]));
  } finally {
    rmSync(dir, { recursive: true, force: true });
  }
});
