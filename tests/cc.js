import { execFileSync, spawn } from "node:child_process";
import { existsSync } from "node:fs";
import { join } from "node:path";

const useSanitizers = process.env.EH_NO_SANITIZE !== "1";

export function cjsonFlags() {
  const srcDir = process.env.EH_CJSON_DIR;
  if (srcDir && existsSync(join(srcDir, "cJSON.c"))) {
    return [`-I${srcDir}`, join(srcDir, "cJSON.c")];
  }
  return execFileSync("pkg-config", ["--cflags", "--libs", "libcjson"], {
    encoding: "utf8",
  })
    .trim()
    .split(/\s+/);
}

export function baseCompileFlags(extra = []) {
  return [
    "-std=c11",
    "-Wall",
    "-Wextra",
    "-Werror",
    "-Wno-unused-parameter",
    "-g",
    "-O1",
    "-fno-omit-frame-pointer",
    ...(useSanitizers
      ? ["-fsanitize=address,undefined", "-fno-sanitize-recover=all"]
      : []),
    ...extra,
  ];
}

export function sanitizerEnv() {
  if (!useSanitizers) return process.env;
  const detectLeaks = process.platform === "linux" ? ":detect_leaks=1" : "";
  return {
    ...process.env,
    ASAN_OPTIONS: `strict_string_checks=1:abort_on_error=1${detectLeaks}`,
    UBSAN_OPTIONS: "print_stacktrace=1:halt_on_error=1",
  };
}

export function compileC(args, { extra = [] } = {}) {
  execFileSync("cc", [...baseCompileFlags(extra), ...args, ...cjsonFlags()], {
    stdio: "pipe",
  });
}

export function runTestBinary(exe, args = [], opts = {}) {
  return execFileSync(exe, args, {
    timeout: 5000,
    stdio: "pipe",
    ...opts,
    env: { ...sanitizerEnv(), ...(opts.env || {}) },
  });
}

export function spawnTestBinary(exe, args = [], opts = {}) {
  return spawn(exe, args, {
    ...opts,
    env: { ...sanitizerEnv(), ...(opts.env || {}) },
  });
}
