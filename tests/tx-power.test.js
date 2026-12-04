import test from "node:test";
import { mkdtempSync, rmSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { compileC, runTestBinary } from "./cc.js";

// Compile the production module against simulated NVS, Hub session, timer and driver.
// Each scenario runs in its own process so the module's statics start clean.
test("Wi-Fi transmit power ceiling and trials", async (t) => {
  const dir = mkdtempSync(join(tmpdir(), "esphub-tx-power-"));
  try {
    const exe = join(dir, "tx-power-test");
    compileC(["src/eh_tx_power.c", "tests/fixtures/tx-power/harness.c", "-o", exe], {
      extra: [
        "-D_POSIX_C_SOURCE=200809L",
        "-Itests/fixtures/tx-power",
        "-Itests/fixtures/wifi",
        "-Iinclude",
        "-Isrc",
      ],
    });
    for (const [scenario, description] of [
      ["default", "apply 8.5 dBm when nothing is saved, and only to a running driver"],
      ["saved", "apply the saved ceiling"],
      ["invalid", "ignore an out-of-range saved ceiling"],
      ["usb", "save at once without a Hub session"],
      ["rounding", "report the driver's rounded value, not the request"],
      ["kept", "keep a trial after 60 s with the Hub session up"],
      ["dropped", "restore the previous ceiling after a Wi-Fi disconnect"],
      ["offline", "restore the previous ceiling when the Hub session is down at 60 s"],
      ["restart", "restore the previous ceiling after a restart during a trial"],
      ["trial-default", "trial a return to the default"],
      ["replace", "restart the trial when a new value arrives"],
      ["late-replace", "a new value cancels an expiry the agent task has not handled"],
      ["usb-during-trial", "a USB change without a Hub session ends a running trial"],
      ["parse", "accept 2-20 dBm in quarter steps and reject anything else"],
      ["save-failed", "change nothing when NVS cannot record the request"],
      ["negative-driver", "format negative driver readings without out-of-bounds access"],
    ]) {
      await t.test(description, () => {
        runTestBinary(exe, [scenario], { encoding: "utf8" });
      });
    }
  } finally {
    rmSync(dir, { recursive: true, force: true });
  }
});
