#!/usr/bin/env python3
"""Linux Raylib/OpenGL rendering benchmark runner, baseline saver, and A/B comparator.

Supports three comparison workflows for optimizing Linux rendering code:
  1. Saved baselines:   save a JSON snapshot before edits (--save baseline), then
                        run `make bench` or `--baseline baseline` after edits.
  2. Offline diff:      compare any two saved JSON runs (--compare base cand).
  3. Live A/B:          compare current build directly against another git commit
                        (--against-git HEAD) or another binary (--compare-bins A B),
                        optionally interleaved across multiple rounds (--rounds 3).
"""

from __future__ import annotations

import argparse
import datetime as dt
import json
import math
import os
import platform
import shutil
import statistics
import subprocess
import sys
import tempfile
from pathlib import Path
from typing import Any

REPO_ROOT = Path(__file__).resolve().parent.parent
DEFAULT_BINARY = REPO_ROOT / "build" / "bench_raylib"
DEFAULT_BENCH_DIR = REPO_ROOT / ".bench"
DEFAULT_BASELINE_NAME = "baseline"
SCHEMA_VERSION = 1


def use_color(no_color: bool) -> bool:
    if no_color or os.environ.get("NO_COLOR"):
        return False
    return sys.stdout.isatty()


def fmt_speedup(ratio: float, color: bool) -> str:
    if ratio <= 0.0:
        return f"{'n/a':>8}"
    text = f"{ratio:>7.2f}x"
    if not color:
        return text
    if ratio >= 1.03:
        return f"\033[32m{text}\033[0m"
    if ratio <= 0.97:
        return f"\033[31m{text}\033[0m"
    return text


def fmt_pct(ratio: float) -> str:
    if ratio <= 0.0:
        return "n/a"
    pct = (ratio - 1.0) * 100.0
    sign = "+" if pct >= 0 else ""
    return f"{sign}{pct:.1f}%"


def geomean(vals: list[float]) -> float:
    pos = [v for v in vals if v > 0.0]
    if not pos:
        return 0.0
    return math.exp(sum(math.log(v) for v in pos) / len(pos))


def read_cpu_model() -> str:
    cpuinfo = Path("/proc/cpuinfo")
    if cpuinfo.is_file():
        try:
            for line in cpuinfo.read_text(encoding="utf-8", errors="replace").splitlines():
                if line.lower().startswith("model name"):
                    _, _, val = line.partition(":")
                    if val.strip():
                        return val.strip()
        except OSError:
            pass
    return platform.processor() or platform.machine()


def get_git_info(cwd: Path = REPO_ROOT) -> dict[str, Any]:
    def _git(*args: str) -> str:
        proc = subprocess.run(
            ["git", *args],
            cwd=str(cwd),
            capture_output=True,
            text=True,
            check=False,
        )
        return proc.stdout.strip() if proc.returncode == 0 else ""

    commit = _git("rev-parse", "HEAD")
    short = _git("rev-parse", "--short=7", "HEAD")
    branch = _git("rev-parse", "--abbrev-ref", "HEAD")
    status = _git("status", "--porcelain")
    return {
        "commit": commit,
        "short": short,
        "branch": branch,
        "dirty": bool(status),
    }


def parse_bench_output(stdout: str) -> tuple[dict[str, str], list[dict[str, Any]]]:
    meta: dict[str, str] = {}
    rows: list[dict[str, Any]] = []
    for line in stdout.splitlines():
        if not line:
            continue
        parts = line.split(",")
        tag = parts[0]
        if tag in ("META", "MEM"):
            if len(parts) > 1 and "backend" not in meta:
                meta["backend"] = parts[1]
            for kv in parts[2:]:
                k, sep, v = kv.partition("=")
                if sep:
                    meta[k] = v
        elif tag == "RESULT" and len(parts) >= 12:
            gpu_us = float(parts[12]) if len(parts) >= 13 and parts[12] else 0.0
            rows.append({
                "label": parts[2],
                "res": parts[3],
                "scale": int(parts[4]),
                "wall_us": float(parts[5]),
                "p50_us": float(parts[6]),
                "p95_us": float(parts[7]),
                "submit_us": float(parts[8]),
                "cpu_us": float(parts[9]),
                "fps": float(parts[10]),
                "shapes": int(parts[11]),
                "gpu_us": gpu_us,
            })
    return meta, rows


def run_bench_once(
    binary: Path,
    iters: int,
    warmup: int,
    case_filter: str | None,
    readback: bool,
) -> tuple[dict[str, str], list[dict[str, Any]]]:
    if not binary.is_file():
        raise FileNotFoundError(
            f"Benchmark binary not found: {binary} (build it with: make build/bench_raylib)"
        )

    cmd = [str(binary), "--iters", str(iters), "--warmup", str(warmup)]
    if case_filter:
        cmd.extend(["--filter", case_filter])
    if readback:
        cmd.append("--readback")

    proc = subprocess.run(cmd, capture_output=True, text=True, check=False)
    if proc.returncode != 0:
        err = proc.stderr.strip() or proc.stdout.strip() or f"exit code {proc.returncode}"
        raise RuntimeError(
            f"Benchmark execution failed ({binary}):\n{err}\n"
            "Hint: Raylib requires an active X11/Wayland OpenGL session (or xvfb-run)."
        )

    meta, rows = parse_bench_output(proc.stdout)
    if not rows:
        raise RuntimeError(
            f"Benchmark produced no RESULT rows ({binary})."
            + (f" Check --filter {case_filter!r}." if case_filter else "")
        )
    return meta, rows


def aggregate_rounds(
    round_results: list[tuple[dict[str, str], list[dict[str, Any]]]],
) -> tuple[dict[str, str], list[dict[str, Any]]]:
    if len(round_results) == 1:
        return round_results[0]

    base_meta = dict(round_results[0][0])
    for key in ("init_ms", "peak_rss_mb"):
        vals = [float(m[key]) for m, _ in round_results if key in m]
        if vals:
            base_meta[key] = f"{statistics.median(vals):.2f}"

    order = [r["label"] for r in round_results[0][1]]
    by_label: dict[str, list[dict[str, Any]]] = {lbl: [] for lbl in order}
    for _, rows in round_results:
        for r in rows:
            by_label.setdefault(r["label"], []).append(r)

    agg_rows: list[dict[str, Any]] = []
    for lbl in order:
        samples = by_label[lbl]
        wall_us = statistics.median(s["wall_us"] for s in samples)
        agg_rows.append({
            "label": lbl,
            "res": samples[0]["res"],
            "scale": samples[0]["scale"],
            "wall_us": round(wall_us, 2),
            "p50_us": round(statistics.median(s["p50_us"] for s in samples), 2),
            "p95_us": round(statistics.median(s["p95_us"] for s in samples), 2),
            "submit_us": round(statistics.median(s["submit_us"] for s in samples), 2),
            "cpu_us": round(statistics.median(s["cpu_us"] for s in samples), 2),
            "gpu_us": round(statistics.median(s["gpu_us"] for s in samples), 2),
            "fps": round(1e6 / wall_us, 1) if wall_us > 0.0 else 0.0,
            "shapes": samples[0]["shapes"],
        })
    return base_meta, agg_rows


def build_run_record(
    *,
    name: str,
    binary: Path,
    meta: dict[str, str],
    rows: list[dict[str, Any]],
    iters: int,
    warmup: int,
    rounds: int,
    case_filter: str | None,
    readback: bool,
    note: str | None = None,
    git_info: dict[str, Any] | None = None,
) -> dict[str, Any]:
    binary_kb = binary.stat().st_size / 1024.0 if binary.is_file() else 0.0
    return {
        "schema": SCHEMA_VERSION,
        "name": name,
        "note": note or "",
        "timestamp": dt.datetime.now().astimezone().isoformat(timespec="seconds"),
        "git": git_info if git_info is not None else get_git_info(),
        "system": {
            "os": f"{platform.system()} {platform.release()}",
            "arch": platform.machine(),
            "cpu": read_cpu_model(),
            "gl_renderer": meta.get("gl_renderer", ""),
            "gl_version": meta.get("gl_version", ""),
        },
        "config": {
            "iters": iters,
            "warmup": warmup,
            "rounds": rounds,
            "filter": case_filter,
            "readback": readback,
        },
        "meta": {
            "backend": meta.get("backend", "raylib"),
            "init_ms": float(meta.get("init_ms", 0.0)),
            "peak_rss_mb": float(meta.get("peak_rss_mb", 0.0)),
            "retains_frame": meta.get("retains_frame") == "1",
            "binary_kb": round(binary_kb, 1),
        },
        "cases": rows,
    }


def resolve_run_path(name_or_path: str, bench_dir: Path) -> Path:
    if not name_or_path or name_or_path in (".", ".."):
        raise ValueError(f"Invalid benchmark name/path: {name_or_path!r}")
    p = Path(name_or_path)
    if p.is_absolute() or os.sep in name_or_path or "/" in name_or_path or name_or_path.endswith(".json"):
        return p
    if ".." in p.parts:
        raise ValueError(f"Invalid benchmark name: {name_or_path!r}")
    return bench_dir / f"{name_or_path}.json"


def save_run(record: dict[str, Any], path: Path) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_suffix(path.suffix + ".tmp")
    tmp.write_text(json.dumps(record, indent=2) + "\n", encoding="utf-8")
    tmp.replace(path)


def load_run(path: Path) -> dict[str, Any]:
    if not path.is_file():
        raise FileNotFoundError(f"Saved benchmark not found: {path}")
    data = json.loads(path.read_text(encoding="utf-8"))
    if not isinstance(data, dict) or "cases" not in data or "meta" not in data:
        raise ValueError(f"Invalid benchmark JSON format: {path}")
    return data


def format_git_tag(record: dict[str, Any]) -> str:
    g = record.get("git") or {}
    short = g.get("short") or "unknown"
    dirty = "*" if g.get("dirty") else ""
    branch = g.get("branch") or ""
    return f"{short}{dirty} ({branch})" if branch else f"{short}{dirty}"


def summarize_cases(cases: list[dict[str, Any]]) -> dict[str, float]:
    w1 = [c["wall_us"] for c in cases if c.get("scale") == 1 and not str(c["label"]).startswith("readback_")]
    w2 = [c["wall_us"] for c in cases if c.get("scale") == 2]
    wall_all = [c["wall_us"] for c in cases]
    cpu_all = [c["cpu_us"] for c in cases if c.get("cpu_us", 0.0) > 0.0]
    gpu_all = [c["gpu_us"] for c in cases if c.get("gpu_us", 0.0) > 0.0]
    return {
        "wall_1x_ms": geomean(w1) / 1000.0,
        "wall_2x_ms": geomean(w2) / 1000.0,
        "wall_all_ms": geomean(wall_all) / 1000.0,
        "cpu_ms": geomean(cpu_all) / 1000.0,
        "gpu_ms": geomean(gpu_all) / 1000.0,
    }


def print_single_report(record: dict[str, Any]) -> None:
    meta = record["meta"]
    sysinfo = record.get("system") or {}
    cfg = record.get("config") or {}
    cases = record["cases"]
    has_gpu = any(c.get("gpu_us", 0.0) > 0.0 for c in cases)

    print("\n=== Linux Raylib/OpenGL Benchmark — 72x16 LED Matrix ===\n")
    print(f"Run:          {record.get('name', 'current')}  [{format_git_tag(record)}]")
    if record.get("note"):
        print(f"Note:         {record['note']}")
    if sysinfo.get("gl_renderer"):
        gl_ver = f" ({sysinfo['gl_version']})" if sysinfo.get("gl_version") else ""
        print(f"GPU:          {sysinfo['gl_renderer']}{gl_ver}")
    if sysinfo.get("cpu"):
        print(f"CPU:          {sysinfo['cpu']}")
    print(
        f"Config:       iters={cfg.get('iters', 0)}, warmup={cfg.get('warmup', 0)}, "
        f"rounds={cfg.get('rounds', 1)}"
        + (f", filter={cfg['filter']}" if cfg.get("filter") else "")
    )
    print(
        f"Process:      init={meta['init_ms']:.1f} ms  |  "
        f"peak RSS={meta['peak_rss_mb']:.1f} MB  |  "
        f"retains_frame={'yes' if meta.get('retains_frame') else 'no'}  |  "
        f"binary={meta.get('binary_kb', 0.0):.0f} KB\n"
    )

    if has_gpu:
        hdr = (
            f"{'Case':<18} {'Surface':>10} {'Shapes':>6} | "
            f"{'Wall ms':>8} {'p50 ms':>8} {'p95 ms':>8} | "
            f"{'Sub ms':>8} {'GPU ms':>8} {'CPU ms':>8} | {'FPS':>7}"
        )
    else:
        hdr = (
            f"{'Case':<18} {'Surface':>10} {'Shapes':>6} | "
            f"{'Wall ms':>8} {'p50 ms':>8} {'p95 ms':>8} | "
            f"{'Sub ms':>8} {'CPU ms':>8} | {'FPS':>7}"
        )
    print(hdr)
    print("-" * len(hdr))

    for c in cases:
        if has_gpu:
            print(
                f"{c['label']:<18} {c['res']:>10} {c['shapes']:>6} | "
                f"{c['wall_us'] / 1000.0:>8.3f} {c['p50_us'] / 1000.0:>8.3f} {c['p95_us'] / 1000.0:>8.3f} | "
                f"{c['submit_us'] / 1000.0:>8.3f} {c['gpu_us'] / 1000.0:>8.3f} {c['cpu_us'] / 1000.0:>8.3f} | "
                f"{c['fps']:>7.1f}"
            )
        else:
            print(
                f"{c['label']:<18} {c['res']:>10} {c['shapes']:>6} | "
                f"{c['wall_us'] / 1000.0:>8.3f} {c['p50_us'] / 1000.0:>8.3f} {c['p95_us'] / 1000.0:>8.3f} | "
                f"{c['submit_us'] / 1000.0:>8.3f} {c['cpu_us'] / 1000.0:>8.3f} | "
                f"{c['fps']:>7.1f}"
            )

    print("-" * len(hdr))
    s = summarize_cases(cases)
    parts = [f"all wall = {s['wall_all_ms']:.3f} ms"]
    if s["wall_1x_ms"] > 0:
        parts.append(f"1x = {s['wall_1x_ms']:.3f} ms")
    if s["wall_2x_ms"] > 0:
        parts.append(f"2x = {s['wall_2x_ms']:.3f} ms")
    if s["cpu_ms"] > 0:
        parts.append(f"CPU = {s['cpu_ms']:.3f} ms")
    if has_gpu and s["gpu_ms"] > 0:
        parts.append(f"GPU = {s['gpu_ms']:.3f} ms")
    print("Geometric mean: " + " | ".join(parts) + "\n")


def compute_comparison(base: dict[str, Any], cand: dict[str, Any]) -> dict[str, Any]:
    cand_by_label = {c["label"]: c for c in cand["cases"]}
    rows: list[dict[str, Any]] = []
    wall_1x: list[float] = []
    wall_2x: list[float] = []
    wall_all: list[float] = []
    cpu_ratios: list[float] = []
    gpu_ratios: list[float] = []

    for b in base["cases"]:
        c = cand_by_label.get(b["label"])
        if not c:
            continue
        w_spd = b["wall_us"] / c["wall_us"] if c["wall_us"] > 0 else 0.0
        c_spd = b["cpu_us"] / c["cpu_us"] if (b["cpu_us"] > 0 and c["cpu_us"] > 0) else 0.0
        g_spd = b.get("gpu_us", 0.0) / c.get("gpu_us", 0.0) if (b.get("gpu_us", 0.0) > 0 and c.get("gpu_us", 0.0) > 0) else 0.0

        if w_spd > 0:
            wall_all.append(w_spd)
            if b.get("scale") == 1 and not str(b["label"]).startswith("readback_"):
                wall_1x.append(w_spd)
            elif b.get("scale") == 2:
                wall_2x.append(w_spd)
        if c_spd > 0:
            cpu_ratios.append(c_spd)
        if g_spd > 0:
            gpu_ratios.append(g_spd)

        rows.append({
            "label": b["label"],
            "res": c["res"],
            "scale": c["scale"],
            "base_shapes": b["shapes"],
            "cand_shapes": c["shapes"],
            "base_wall_us": b["wall_us"],
            "cand_wall_us": c["wall_us"],
            "wall_speedup": w_spd,
            "base_p95_us": b["p95_us"],
            "cand_p95_us": c["p95_us"],
            "base_cpu_us": b["cpu_us"],
            "cand_cpu_us": c["cpu_us"],
            "cpu_speedup": c_spd,
            "base_gpu_us": b.get("gpu_us", 0.0),
            "cand_gpu_us": c.get("gpu_us", 0.0),
            "gpu_speedup": g_spd,
        })

    return {
        "base": {
            "name": base.get("name", "base"),
            "timestamp": base.get("timestamp", ""),
            "git": base.get("git", {}),
            "note": base.get("note", ""),
            "meta": base.get("meta", {}),
            "system": base.get("system", {}),
        },
        "cand": {
            "name": cand.get("name", "new"),
            "timestamp": cand.get("timestamp", ""),
            "git": cand.get("git", {}),
            "note": cand.get("note", ""),
            "meta": cand.get("meta", {}),
            "system": cand.get("system", {}),
        },
        "rows": rows,
        "summary": {
            "wall_all_speedup": geomean(wall_all),
            "wall_1x_speedup": geomean(wall_1x),
            "wall_2x_speedup": geomean(wall_2x),
            "cpu_speedup": geomean(cpu_ratios),
            "gpu_speedup": geomean(gpu_ratios),
        },
    }


def print_comparison_report(base: dict[str, Any], cand: dict[str, Any], color: bool) -> None:
    comp = compute_comparison(base, cand)
    rows = comp["rows"]
    if not rows:
        print("No matching benchmark cases between baseline and candidate.", file=sys.stderr)
        return

    b_meta = base["meta"]
    c_meta = cand["meta"]
    b_sys = base.get("system") or {}
    c_sys = cand.get("system") or {}
    has_gpu = any(r["base_gpu_us"] > 0.0 and r["cand_gpu_us"] > 0.0 for r in rows)

    print("\n=== Linux Raylib/OpenGL Benchmark Comparison — 72x16 LED Matrix ===\n")
    print(f"Baseline:      {base.get('name', 'base')}  [{format_git_tag(base)}]  {base.get('timestamp', '')}")
    if base.get("note"):
        print(f"  Note:        {base['note']}")
    print(f"Candidate:     {cand.get('name', 'new')}  [{format_git_tag(cand)}]  {cand.get('timestamp', '')}")
    if cand.get("note"):
        print(f"  Note:        {cand['note']}")

    b_gpu = b_sys.get("gl_renderer", "")
    c_gpu = c_sys.get("gl_renderer", "")
    if b_gpu and c_gpu and b_gpu != c_gpu:
        print(f"WARNING:       GPU renderer changed! Base={b_gpu!r} vs New={c_gpu!r}")
    elif c_gpu or b_gpu:
        gl_ver = c_sys.get("gl_version") or b_sys.get("gl_version") or ""
        print(f"GPU:           {c_gpu or b_gpu}" + (f" ({gl_ver})" if gl_ver else ""))

    init_spd = b_meta["init_ms"] / c_meta["init_ms"] if c_meta["init_ms"] > 0 else 0.0
    rss_diff = c_meta["peak_rss_mb"] - b_meta["peak_rss_mb"]
    print(
        f"\nInit time:     Base {b_meta['init_ms']:6.1f} ms  |  New {c_meta['init_ms']:6.1f} ms"
        + (f"  ({init_spd:.2f}x)" if init_spd > 0 else "")
    )
    print(
        f"Peak RSS:      Base {b_meta['peak_rss_mb']:6.1f} MB  |  New {c_meta['peak_rss_mb']:6.1f} MB  ({rss_diff:+.1f} MB)"
    )
    print(
        f"Retains frame: Base {'yes' if b_meta.get('retains_frame') else 'no ':3s}        |  "
        f"New {'yes' if c_meta.get('retains_frame') else 'no'}"
    )
    print(
        f"Binary size:   Base {b_meta.get('binary_kb', 0.0):6.0f} KB  |  New {c_meta.get('binary_kb', 0.0):6.0f} KB\n"
    )

    if has_gpu:
        hdr = (
            f"{'Case':<18} {'Surface':>10} {'Shapes':>6} | "
            f"{'Base ms':>8} {'New ms':>8} {'Speedup':>8} | "
            f"{'Base CPU':>8} {'New CPU':>8} {'CPU Spd':>8} | "
            f"{'Base GPU':>8} {'New GPU':>8} {'GPU Spd':>8}"
        )
    else:
        hdr = (
            f"{'Case':<18} {'Surface':>10} {'Shapes':>6} | "
            f"{'Base ms':>8} {'New ms':>8} {'Speedup':>8} | "
            f"{'Base CPU':>8} {'New CPU':>8} {'CPU Spd':>8} | "
            f"{'New p95':>8}"
        )
    print(hdr)
    print("-" * len(hdr))

    for r in rows:
        w_str = fmt_speedup(r["wall_speedup"], color)
        c_str = fmt_speedup(r["cpu_speedup"], color)
        if has_gpu:
            g_str = fmt_speedup(r["gpu_speedup"], color)
            print(
                f"{r['label']:<18} {r['res']:>10} {r['cand_shapes']:>6} | "
                f"{r['base_wall_us'] / 1000.0:>8.3f} {r['cand_wall_us'] / 1000.0:>8.3f} {w_str} | "
                f"{r['base_cpu_us'] / 1000.0:>8.3f} {r['cand_cpu_us'] / 1000.0:>8.3f} {c_str} | "
                f"{r['base_gpu_us'] / 1000.0:>8.3f} {r['cand_gpu_us'] / 1000.0:>8.3f} {g_str}"
            )
        else:
            print(
                f"{r['label']:<18} {r['res']:>10} {r['cand_shapes']:>6} | "
                f"{r['base_wall_us'] / 1000.0:>8.3f} {r['cand_wall_us'] / 1000.0:>8.3f} {w_str} | "
                f"{r['base_cpu_us'] / 1000.0:>8.3f} {r['cand_cpu_us'] / 1000.0:>8.3f} {c_str} | "
                f"{r['cand_p95_us'] / 1000.0:>8.3f}"
            )

    print("-" * len(hdr))
    s = comp["summary"]
    parts: list[str] = []
    if s["wall_1x_speedup"] > 0:
        parts.append(f"1x wall = {s['wall_1x_speedup']:.2f}x ({fmt_pct(s['wall_1x_speedup'])})")
    if s["wall_2x_speedup"] > 0:
        parts.append(f"2x wall = {s['wall_2x_speedup']:.2f}x ({fmt_pct(s['wall_2x_speedup'])})")
    if not parts and s["wall_all_speedup"] > 0:
        parts.append(f"wall = {s['wall_all_speedup']:.2f}x ({fmt_pct(s['wall_all_speedup'])})")
    if s["cpu_speedup"] > 0:
        parts.append(f"CPU = {s['cpu_speedup']:.2f}x ({fmt_pct(s['cpu_speedup'])})")
    if has_gpu and s["gpu_speedup"] > 0:
        parts.append(f"GPU = {s['gpu_speedup']:.2f}x ({fmt_pct(s['gpu_speedup'])})")
    print("Geometric mean speedup (New over Base): " + " | ".join(parts))

    best = max(rows, key=lambda r: r["wall_speedup"])
    worst = min(rows, key=lambda r: r["wall_speedup"])
    print(
        f"Best: {best['label']} ({best['wall_speedup']:.2f}x, {fmt_pct(best['wall_speedup'])})  |  "
        f"Worst: {worst['label']} ({worst['wall_speedup']:.2f}x, {fmt_pct(worst['wall_speedup'])})\n"
    )


def list_saved_runs(bench_dir: Path) -> int:
    if not bench_dir.is_dir():
        print(f"No saved benchmark runs yet in {bench_dir}")
        return 0
    files = sorted(bench_dir.glob("*.json"), key=lambda p: p.stat().st_mtime)
    if not files:
        print(f"No saved benchmark runs yet in {bench_dir}")
        return 0

    hdr = (
        f"{'Name':<20} {'Timestamp':<20} {'Commit':<10} "
        f"{'1x ms':>8} {'2x ms':>8} {'CPU ms':>8} {'Cases':>5}  Note"
    )
    print(f"\nSaved benchmark runs in {bench_dir}:\n")
    print(hdr)
    print("-" * len(hdr))
    for path in files:
        try:
            rec = load_run(path)
        except Exception as exc:
            print(f"{path.stem:<20} <unreadable: {exc}>")
            continue
        s = summarize_cases(rec["cases"])
        g = rec.get("git") or {}
        commit = (g.get("short") or "?") + ("*" if g.get("dirty") else "")
        ts = str(rec.get("timestamp", ""))[:19].replace("T", " ")
        print(
            f"{path.stem:<20} {ts:<20} {commit:<10} "
            f"{s['wall_1x_ms']:>8.3f} {s['wall_2x_ms']:>8.3f} {s['cpu_ms']:>8.3f} "
            f"{len(rec['cases']):>5}  {rec.get('note', '')}"
        )
    print()
    return 0


def run_single_target(
    binary: Path,
    *,
    name: str,
    iters: int,
    warmup: int,
    rounds: int,
    case_filter: str | None,
    readback: bool,
    note: str | None,
    git_info: dict[str, Any] | None = None,
) -> dict[str, Any]:
    results = [
        run_bench_once(binary, iters, warmup, case_filter, readback)
        for _ in range(rounds)
    ]
    meta, rows = aggregate_rounds(results)
    return build_run_record(
        name=name,
        binary=binary,
        meta=meta,
        rows=rows,
        iters=iters,
        warmup=warmup,
        rounds=rounds,
        case_filter=case_filter,
        readback=readback,
        note=note,
        git_info=git_info,
    )


def run_ab_binaries(
    bin_a: Path,
    bin_b: Path,
    *,
    name_a: str,
    name_b: str,
    iters: int,
    warmup: int,
    rounds: int,
    case_filter: str | None,
    readback: bool,
    note_b: str | None = None,
    git_a: dict[str, Any] | None = None,
    git_b: dict[str, Any] | None = None,
) -> tuple[dict[str, Any], dict[str, Any]]:
    """Run bin_a and bin_b interleaved across rounds to minimize thermal/clock drift."""
    res_a: list[tuple[dict[str, str], list[dict[str, Any]]]] = []
    res_b: list[tuple[dict[str, str], list[dict[str, Any]]]] = []
    for _ in range(rounds):
        res_a.append(run_bench_once(bin_a, iters, warmup, case_filter, readback))
        res_b.append(run_bench_once(bin_b, iters, warmup, case_filter, readback))

    meta_a, rows_a = aggregate_rounds(res_a)
    meta_b, rows_b = aggregate_rounds(res_b)
    rec_a = build_run_record(
        name=name_a,
        binary=bin_a,
        meta=meta_a,
        rows=rows_a,
        iters=iters,
        warmup=warmup,
        rounds=rounds,
        case_filter=case_filter,
        readback=readback,
        git_info=git_a,
    )
    rec_b = build_run_record(
        name=name_b,
        binary=bin_b,
        meta=meta_b,
        rows=rows_b,
        iters=iters,
        warmup=warmup,
        rounds=rounds,
        case_filter=case_filter,
        readback=readback,
        note=note_b,
        git_info=git_b,
    )
    return rec_a, rec_b


def run_against_git_ref(
    ref: str,
    cand_binary: Path,
    *,
    iters: int,
    warmup: int,
    rounds: int,
    case_filter: str | None,
    readback: bool,
    note: str | None,
) -> tuple[dict[str, Any], dict[str, Any]]:
    # Verify ref exists first.
    rev = subprocess.run(
        ["git", "rev-parse", "--verify", f"{ref}^{{commit}}"],
        cwd=str(REPO_ROOT),
        capture_output=True,
        text=True,
        check=False,
    )
    if rev.returncode != 0:
        raise RuntimeError(f"Git ref not found: {ref!r}")

    tmp_dir = Path(tempfile.mkdtemp(prefix="markee-bench-git-"))
    worktree_added = False
    try:
        add = subprocess.run(
            ["git", "worktree", "add", "--detach", str(tmp_dir), ref],
            cwd=str(REPO_ROOT),
            capture_output=True,
            text=True,
            check=False,
        )
        if add.returncode != 0:
            raise RuntimeError(f"git worktree add failed for {ref!r}:\n{add.stderr.strip()}")
        worktree_added = True

        jobs = str(os.cpu_count() or 4)
        print(f"Building benchmark for git ref {ref} in temporary worktree...", file=sys.stderr)
        build = subprocess.run(
            ["make", "-C", str(tmp_dir), f"-j{jobs}", "build/bench_raylib"],
            capture_output=True,
            text=True,
            check=False,
        )
        if build.returncode != 0:
            raise RuntimeError(
                f"Failed to build build/bench_raylib for git ref {ref!r}:\n{build.stderr.strip()}\n"
                "Note: if this commit predates Linux benchmark support, use --save / --baseline instead."
            )

        ref_bin = tmp_dir / "build" / "bench_raylib"
        git_a = get_git_info(tmp_dir)
        git_b = get_git_info(REPO_ROOT)
        return run_ab_binaries(
            ref_bin,
            cand_binary,
            name_a=f"git:{ref}",
            name_b="working",
            iters=iters,
            warmup=warmup,
            rounds=rounds,
            case_filter=case_filter,
            readback=readback,
            note_b=note,
            git_a=git_a,
            git_b=git_b,
        )
    finally:
        if worktree_added:
            subprocess.run(
                ["git", "worktree", "remove", "--force", str(tmp_dir)],
                cwd=str(REPO_ROOT),
                capture_output=True,
                check=False,
            )
        shutil.rmtree(tmp_dir, ignore_errors=True)


def build_arg_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(
        description="Linux Raylib/OpenGL rendering benchmark runner and A/B comparator.",
    )
    p.add_argument(
        "binary",
        nargs="?",
        default=str(DEFAULT_BINARY),
        help="Path to bench_raylib binary (default: build/bench_raylib)",
    )
    p.add_argument("--iters", type=int, default=120, help="Timed frames per case (default: 120)")
    p.add_argument("--warmup", type=int, default=10, help="Warmup frames per case (default: 10)")
    p.add_argument(
        "--rounds",
        type=int,
        default=1,
        help="Full passes to run, taking per-case median (interleaved in A/B modes; default: 1)",
    )
    p.add_argument("--filter", dest="case_filter", default=None, help="Only run cases containing SUBSTR")
    p.add_argument(
        "--readback",
        action="store_true",
        help="Also benchmark offscreen RGBA8 CPU readback (--layer-shell path)",
    )
    p.add_argument(
        "--save",
        metavar="NAME_OR_PATH",
        help="Save results to JSON (bare name saves to <bench-dir>/<name>.json)",
    )
    p.add_argument("--note", default=None, help="Optional note stored in saved JSON metadata")
    p.add_argument(
        "--baseline",
        metavar="NAME_OR_PATH",
        help="Compare current run against this saved baseline JSON",
    )
    p.add_argument(
        "--no-baseline",
        action="store_true",
        help="Do not auto-compare against .bench/baseline.json",
    )
    p.add_argument(
        "--bench-dir",
        type=Path,
        default=DEFAULT_BENCH_DIR,
        help=f"Directory for named saved runs (default: {DEFAULT_BENCH_DIR})",
    )
    p.add_argument("--list", action="store_true", help="List saved benchmark runs and exit")
    p.add_argument(
        "--compare",
        nargs=2,
        metavar=("BASE", "CAND"),
        help="Compare two saved JSON runs offline without running the benchmark",
    )
    p.add_argument(
        "--compare-bins",
        nargs=2,
        metavar=("BIN_A", "BIN_B"),
        help="Run two benchmark binaries directly (interleaved when --rounds > 1) and compare",
    )
    p.add_argument(
        "--against-git",
        metavar="REF",
        help="Build git REF in a temporary worktree and A/B compare against current binary",
    )
    p.add_argument("--json", action="store_true", dest="as_json", help="Print JSON output to stdout")
    p.add_argument("--no-color", action="store_true", help="Disable ANSI colors")
    return p


def main(argv: list[str] | None = None) -> int:
    parser = build_arg_parser()
    args = parser.parse_args(argv)

    if args.iters <= 0:
        parser.error("--iters must be > 0")
    if args.warmup < 0:
        parser.error("--warmup must be >= 0")
    if args.rounds <= 0:
        parser.error("--rounds must be > 0")

    color = use_color(args.no_color)

    try:
        if args.list:
            return list_saved_runs(args.bench_dir)

        if args.compare:
            base_path = resolve_run_path(args.compare[0], args.bench_dir)
            cand_path = resolve_run_path(args.compare[1], args.bench_dir)
            base_rec = load_run(base_path)
            cand_rec = load_run(cand_path)
            if args.as_json:
                print(json.dumps(compute_comparison(base_rec, cand_rec), indent=2))
            else:
                print_comparison_report(base_rec, cand_rec, color)
            return 0

        if args.compare_bins:
            bin_a, bin_b = Path(args.compare_bins[0]), Path(args.compare_bins[1])
            base_rec, cand_rec = run_ab_binaries(
                bin_a,
                bin_b,
                name_a=bin_a.name,
                name_b=bin_b.name,
                iters=args.iters,
                warmup=args.warmup,
                rounds=args.rounds,
                case_filter=args.case_filter,
                readback=args.readback,
                note_b=args.note,
            )
            if args.save:
                save_path = resolve_run_path(args.save, args.bench_dir)
                cand_rec["name"] = save_path.stem
                save_run(cand_rec, save_path)
                if not args.as_json:
                    print(f"Saved candidate run to {save_path}", file=sys.stderr)
            if args.as_json:
                print(json.dumps(compute_comparison(base_rec, cand_rec), indent=2))
            else:
                print_comparison_report(base_rec, cand_rec, color)
            return 0

        if args.against_git:
            cand_bin = Path(args.binary)
            base_rec, cand_rec = run_against_git_ref(
                args.against_git,
                cand_bin,
                iters=args.iters,
                warmup=args.warmup,
                rounds=args.rounds,
                case_filter=args.case_filter,
                readback=args.readback,
                note=args.note,
            )
            if args.save:
                save_path = resolve_run_path(args.save, args.bench_dir)
                cand_rec["name"] = save_path.stem
                save_run(cand_rec, save_path)
                if not args.as_json:
                    print(f"Saved candidate run to {save_path}", file=sys.stderr)
            if args.as_json:
                print(json.dumps(compute_comparison(base_rec, cand_rec), indent=2))
            else:
                print_comparison_report(base_rec, cand_rec, color)
            return 0

        # Standard single-binary run (+ optional save, + optional baseline comparison).
        save_path: Path | None = None
        run_name = "current"
        if args.save:
            save_path = resolve_run_path(args.save, args.bench_dir)
            run_name = save_path.stem

        # Load baseline BEFORE saving (auto-compare against .bench/baseline.json unless saving baseline itself).
        baseline_rec: dict[str, Any] | None = None
        if args.baseline:
            baseline_rec = load_run(resolve_run_path(args.baseline, args.bench_dir))
        elif not args.no_baseline:
            default_base = args.bench_dir / f"{DEFAULT_BASELINE_NAME}.json"
            saving_default = save_path is not None and save_path.resolve() == default_base.resolve()
            if default_base.is_file() and not saving_default:
                baseline_rec = load_run(default_base)

        record = run_single_target(
            Path(args.binary),
            name=run_name,
            iters=args.iters,
            warmup=args.warmup,
            rounds=args.rounds,
            case_filter=args.case_filter,
            readback=args.readback,
            note=args.note,
        )

        if save_path is not None:
            save_run(record, save_path)

        if args.as_json:
            out = compute_comparison(baseline_rec, record) if baseline_rec else record
            print(json.dumps(out, indent=2))
        else:
            if baseline_rec is not None:
                print_comparison_report(baseline_rec, record, color)
            else:
                print_single_report(record)
                if save_path is None:
                    print("Tip: run 'make bench-save' to save a baseline for future comparisons.\n")
            if save_path is not None:
                print(f"Saved benchmark run to {save_path}\n")
        return 0
    except (FileNotFoundError, RuntimeError, ValueError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
