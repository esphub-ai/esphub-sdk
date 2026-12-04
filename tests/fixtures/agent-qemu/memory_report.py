#!/usr/bin/env python3
"""Collect ESP-IDF static footprint (Flash/DRAM/IRAM), GCC -fstack-usage frames,
and QEMU runtime heap/stack watermarks for eh_agent, enforce CI budgets,
and publish a concise scorecard to stdout and GitHub Step Summary."""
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
    """Keep only table header lines and rows matching `needle` (supports esp-idf-size v1 & v2)."""
    lines = [l for l in text.splitlines() if l.strip()]
    if not lines:
        return ""
    header: list[str] = []
    rows: list[str] = []
    for line in lines:
        is_header_row = (
            "Archive File" in line
            or "Object File" in line
            or line.lstrip().startswith(("┏", "┃", "┡", "┌", "├", "+-"))
        )
        if is_header_row and not rows:
            header.append(line)
            continue
        if needle in line:
            rows.append(line)
    if not rows:
        return ""
    return "\n".join(header + rows)


def parse_archive_metrics(text: str, archive: str = "libeh_agent.a") -> dict[str, int]:
    """Extract static_ram and flash bytes for `archive` across esp-idf-size v1 and v2 tables."""
    lines = [l for l in text.splitlines() if l.strip()]
    v2_headers: list[str] = []
    for line in lines:
        if "Archive File" in line and "┃" in line:
            v2_headers = [c.strip() for c in line.strip().strip("┃").split("┃")]
            continue
        if archive not in line:
            continue
        # esp-idf-size v2 (IDF 6.x): Unicode box columns
        if "│" in line and v2_headers:
            cols = [c.strip() for c in line.strip().strip("│").split("│")]
            by_name: dict[str, int] = {}
            for name, val in zip(v2_headers, cols):
                if name not in by_name:  # first occurrence is the section subtotal (IRAM, DIRAM, Flash Code, Flash Data)
                    try:
                        by_name[name] = int(val)
                    except ValueError:
                        pass
            if "DIRAM" in by_name and "Flash Code" in by_name:
                static_ram = by_name.get("IRAM", 0) + by_name.get("DIRAM", 0)
                flash = by_name.get("Flash Code", 0) + by_name.get("Flash Data", 0)
                return {
                    "static_ram": static_ram,
                    "flash": flash,
                    "total": by_name.get("Total Size", static_ram + flash),
                }
        # esp-idf-size v1 (IDF 5.x): whitespace columns
        # Archive DRAM(.data .bss) IRAM(.text .vectors) ram_st_total Flash(.text .rodata .appdesc) flash_total
        parts = line.split()
        if len(parts) >= 10 and parts[0] == archive:
            try:
                nums = [int(x) for x in parts[1:10]]
                return {
                    "static_ram": nums[4],  # ram_st_total
                    "flash": nums[8],       # flash_total
                    "total": nums[4] + nums[8],
                }
            except ValueError:
                pass
    return {}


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
    parser.add_argument("--max-static-ram", type=int, help="Max static DRAM+IRAM bytes for libeh_agent.a")
    parser.add_argument("--max-flash", type=int, help="Max Flash bytes for libeh_agent.a")
    parser.add_argument("--max-stack-frame", type=int, help="Max single-function stack frame bytes in eh_agent")
    parser.add_argument("--max-heap-retained", type=int, help="Max net retained internal RAM bytes in QEMU")
    parser.add_argument("--max-heap-peak", type=int, help="Max peak internal RAM delta bytes in QEMU")
    parser.add_argument("--max-agent-stack-peak", type=int, help="Max eh_agent task stack peak bytes in QEMU")
    args = parser.parse_args()

    build = args.build_dir.resolve()
    maps = sorted(build.glob("*.map"))
    lines = [f"## Memory Footprint — {args.label}", ""]
    checks: list[tuple[str, int | None, int]] = []
    failures: list[str] = []

    archive_metrics: dict[str, int] = {}
    comp_table = ""
    file_table = ""
    if maps:
        map_file = maps[0]
        archives_raw = run_idf_size(map_file, "--archives")
        files_raw = run_idf_size(map_file, "--files")
        archive_metrics = parse_archive_metrics(archives_raw, "libeh_agent.a")
        comp_table = filter_table(archives_raw, "libeh_agent.a")
        file_table = filter_table(files_raw, "eh_")

    stack_rows = collect_stack_usage(build)
    max_frame = stack_rows[0][0] if stack_rows else None
    max_frame_fn = f"{stack_rows[0][1]} ({stack_rows[0][2]})" if stack_rows else "n/a"

    mem = parse_uart_memory(args.uart) if args.uart else {}
    retained = (mem["heap_before"] - mem["heap_after"]) if "heap_before" in mem and "heap_after" in mem else None
    peak_delta = (mem["heap_before"] - mem["heap_min"]) if "heap_before" in mem and "heap_min" in mem else None
    stack_peak = mem.get("agent_stack_peak")

    if args.max_static_ram is not None:
        checks.append(("Static RAM (`libeh_agent.a` DRAM+IRAM)", archive_metrics.get("static_ram"), args.max_static_ram))
    if args.max_flash is not None:
        checks.append(("Flash (`libeh_agent.a` code+rodata)", archive_metrics.get("flash"), args.max_flash))
    if args.max_stack_frame is not None:
        checks.append((f"Max stack frame (`{max_frame_fn}`)", max_frame, args.max_stack_frame))
    if args.max_heap_retained is not None:
        checks.append(("QEMU net retained internal heap", retained, args.max_heap_retained))
    if args.max_heap_peak is not None:
        checks.append(("QEMU peak internal heap delta", peak_delta, args.max_heap_peak))
    if args.max_agent_stack_peak is not None:
        checks.append(("QEMU `eh_agent` task stack peak", stack_peak, args.max_agent_stack_peak))

    if checks:
        lines += [
            "### Watermark Budget Checks",
            "| Metric | Actual | Watermark | Headroom | Status |",
            "|---|---:|---:|---:|---|",
        ]
        for metric, actual, limit in checks:
            if actual is None:
                lines.append(f"| {metric} | _missing_ | {limit:,} B | — | FAIL |")
                failures.append(f"{metric}: metric missing (watermark {limit:,} B)")
            elif actual > limit:
                over = actual - limit
                lines.append(f"| {metric} | **{actual:,} B** | {limit:,} B | -{over:,} B | FAIL |")
                failures.append(f"{metric}: {actual:,} B exceeds watermark {limit:,} B (+{over:,} B)")
            else:
                headroom = limit - actual
                lines.append(f"| {metric} | {actual:,} B | {limit:,} B | +{headroom:,} B | PASS |")
        lines.append("")

    if comp_table:
        lines += ["### Component Static Size (`libeh_agent.a`)", "```text", comp_table, "```", ""]
    if file_table:
        lines += ["### Per-File Static Size (`eh_*.c`)", "```text", file_table, "```", ""]

    if stack_rows:
        lines += [
            "### Top Stack Frames (`-fstack-usage`, `eh_agent`)",
            "| Function | Location | Frame (B) | Qualifier |",
            "|---|---|---:|---|",
        ]
        for size, func, loc, qual in stack_rows[:15]:
            lines.append(f"| `{func}` | `{loc}` | {size} | `{qual}` |")
        lines.append("")

    if mem:
        lines += [
            "### Runtime QEMU Memory Watermarks (Internal 8-bit RAM)",
            "| Metric | Bytes |",
            "|---|---:|",
            f"| Internal heap before `eh_agent_start()` | {mem.get('heap_before', 0):,} |",
            f"| Internal heap after online session | {mem.get('heap_after', 0):,} |",
            f"| Net retained internal heap | {retained if retained is not None else 0:,} |",
            f"| Peak internal heap delta (`before - min_free`) | {peak_delta if peak_delta is not None else 0:,} |",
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

    if failures:
        print("Memory watermark check FAILED:", file=sys.stderr)
        for msg in failures:
            print(f"  - {msg}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
