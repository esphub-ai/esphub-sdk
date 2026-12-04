#!/usr/bin/env python3
"""Collect ESP-IDF static footprint (Flash/DRAM/IRAM), GCC -fstack-usage frames,
and QEMU runtime heap/stack watermarks for eh_agent, and publish to GitHub Step Summary."""
import argparse
import os
import re
import subprocess
import sys
from pathlib import Path


def run_idf_size(map_file: Path, mode_flag: str) -> str:
    proc = subprocess.run(
        [sys.executable, "-m", "esp_idf_size", mode_flag, str(map_file)],
        text=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
    )
    return proc.stdout if proc.returncode == 0 else ""


def filter_table(text: str, needle: str) -> str:
    lines = [l for l in text.splitlines() if l.strip()]
    if not lines:
        return ""
    keep = []
    header_done = False
    for line in lines:
        if not header_done:
            keep.append(line)
            if "---" in line or "───" in line or "===" in line:
                header_done = True
            continue
        if needle in line:
            keep.append(line)
    return "\n".join(keep) if any(needle in l for l in keep) else ""


def collect_stack_usage(build_dir: Path) -> list[tuple[int, str, str, str]]:
    eh_dir = build_dir / "esp-idf" / "eh_agent"
    rows: list[tuple[int, str, str, str]] = []
    if not eh_dir.is_dir():
        return rows
    for su in sorted(eh_dir.rglob("*.su")):
        for line in su.read_text(errors="replace").splitlines():
            parts = line.split("\t")
            if len(parts) < 3:
                continue
            loc_fn, size_s, qual = parts[0], parts[1], parts[2]
            try:
                size = int(size_s)
            except ValueError:
                continue
            # Format: /path/to/file.c:line:col:func_name
            m = re.search(r"([^/\\]+\.[ch]):(\d+):\d+:(.+)$", loc_fn)
            if m:
                file_line = f"{m.group(1)}:{m.group(2)}"
                func = m.group(3)
            else:
                file_line = su.stem
                func = loc_fn
            rows.append((size, func, file_line, qual))
    rows.sort(key=lambda r: (-r[0], r[1]))
    return rows


def parse_uart_memory(uart_path: Path) -> dict[str, int]:
    if not uart_path.is_file():
        return {}
    text = uart_path.read_text(errors="replace")
    m = re.search(r"ESPHUB-AGENT-QEMU MEMORY (.+)", text)
    if not m:
        return {}
    result: dict[str, int] = {}
    for pair in m.group(1).strip().split():
        if "=" in pair:
            k, v = pair.split("=", 1)
            try:
                result[k] = int(v)
            except ValueError:
                pass
    return result


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path, required=True)
    parser.add_argument("--label", default="ESP-IDF")
    parser.add_argument("--uart", type=Path)
    args = parser.parse_args()

    build = args.build_dir.resolve()
    maps = sorted(build.glob("*.map"))
    lines = [f"## Memory Footprint — {args.label}", ""]

    if maps:
        map_file = maps[0]
        comp_table = filter_table(run_idf_size(map_file, "--archives"), "libeh_agent.a")
        file_table = filter_table(run_idf_size(map_file, "--files"), "eh_")
        if comp_table:
            lines += ["### Component Static Size (`libeh_agent.a`)", "```text", comp_table, "```", ""]
        if file_table:
            lines += ["### Per-File Static Size (`eh_*.c`)", "```text", file_table, "```", ""]
    else:
        lines += ["_No `.map` file found in build directory._", ""]

    stack_rows = collect_stack_usage(build)
    if stack_rows:
        lines += [
            "### Top Stack Frames (`-fstack-usage`, `eh_agent`)",
            "| Function | Location | Frame (B) | Qualifier |",
            "|---|---|---:|---|",
        ]
        for size, func, loc, qual in stack_rows[:15]:
            lines.append(f"| `{func}` | `{loc}` | {size} | `{qual}` |")
        lines.append("")

    if args.uart:
        mem = parse_uart_memory(args.uart)
        if mem:
            retained = mem.get("heap_before", 0) - mem.get("heap_after", 0)
            peak_delta = mem.get("heap_before", 0) - mem.get("heap_min", 0)
            lines += [
                "### Runtime QEMU Memory Watermarks (Internal 8-bit RAM)",
                "| Metric | Bytes |",
                "|---|---:|",
                f"| Internal heap before `eh_agent_start()` | {mem.get('heap_before', 0):,} |",
                f"| Internal heap after online session | {mem.get('heap_after', 0):,} |",
                f"| Net retained internal heap | {retained:,} |",
                f"| Peak internal heap delta (`before - min_free`) | {peak_delta:,} |",
                f"| Largest free internal block | {mem.get('heap_largest', 0):,} |",
                f"| `eh_agent` stack peak / total | {mem.get('agent_stack_peak', 0):,} / {mem.get('agent_stack_total', 0):,} |",
                f"| `eh_agent` stack headroom (HWM) | {mem.get('agent_stack_hwm', 0):,} |",
                "",
            ]

    report = "\n".join(lines)
    print(report)

    summary = os.environ.get("GITHUB_STEP_SUMMARY")
    if summary:
        with open(summary, "a", encoding="utf-8") as f:
            f.write(report + "\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
