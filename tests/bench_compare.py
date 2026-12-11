#!/usr/bin/env python3
"""Run Metal vs Raylib backend benchmarks and print a side-by-side comparison."""

import math
import subprocess
import sys
from pathlib import Path


def run_bench(binary: str, iters: str | None) -> tuple[dict[str, str], list[dict[str, str]]]:
    cmd = [binary] + ([iters] if iters else [])
    proc = subprocess.run(cmd, capture_output=True, text=True, check=True)
    meta: dict[str, str] = {}
    rows: list[dict[str, str]] = []
    for line in proc.stdout.splitlines():
        parts = line.split(",")
        if parts[0] in ("META", "MEM"):
            for kv in parts[2:]:
                k, _, v = kv.partition("=")
                meta[k] = v
        elif parts[0] == "RESULT":
            rows.append({
                "label": parts[2],
                "res": parts[3],
                "scale": parts[4],
                "wall_us": float(parts[5]),
                "p50_us": float(parts[6]),
                "p95_us": float(parts[7]),
                "submit_us": float(parts[8]),
                "cpu_us": float(parts[9]),
                "fps": float(parts[10]),
                "shapes": int(parts[11]),
            })
    return meta, rows


def geomean(vals: list[float]) -> float:
    return math.exp(sum(math.log(v) for v in vals) / len(vals)) if vals else 0.0


def main() -> int:
    if len(sys.argv) < 3:
        print(f"usage: {sys.argv[0]} <bench_metal> <bench_raylib> [iters]", file=sys.stderr)
        return 2

    metal_bin, raylib_bin = sys.argv[1], sys.argv[2]
    iters = sys.argv[3] if len(sys.argv) > 3 and sys.argv[3] else None

    m_meta, m_rows = run_bench(metal_bin, iters)
    r_meta, r_rows = run_bench(raylib_bin, iters)
    r_by_label = {r["label"]: r for r in r_rows}

    print("\n=== Metal (native macOS) vs Raylib (OpenGL) — 72x16 LED Matrix ===\n")
    print(f"Init time:    Metal {float(m_meta.get('init_ms', 0)):6.1f} ms  |  Raylib {float(r_meta.get('init_ms', 0)):6.1f} ms")
    print(f"Peak RSS:     Metal {float(m_meta.get('peak_rss_mb', 0)):6.1f} MB  |  Raylib {float(r_meta.get('peak_rss_mb', 0)):6.1f} MB")
    print(f"Retains frame: Metal {'yes (0-draw idle)' if m_meta.get('retains_frame') == '1' else 'no':17s} |  Raylib {'yes' if r_meta.get('retains_frame') == '1' else 'no (redraws every tick)'}")
    print(f"Binary size:  Metal {Path(metal_bin).stat().st_size / 1024:6.0f} KB  |  Raylib {Path(raylib_bin).stat().st_size / 1024:6.0f} KB (+ libraylib.dylib)\n")

    hdr = (
        f"{'Case':<18} {'Surface':>10} {'Shapes':>6} | "
        f"{'Metal ms':>8} {'Raylib ms':>9} {'Speedup':>8} | "
        f"{'M CPU ms':>8} {'R CPU ms':>8} {'CPU Spd':>8}"
    )
    print(hdr)
    print("-" * len(hdr))

    wall_ratios_1x: list[float] = []
    wall_ratios_2x: list[float] = []
    cpu_ratios: list[float] = []

    for m in m_rows:
        r = r_by_label.get(m["label"])
        if not r:
            continue
        w_spd = r["wall_us"] / m["wall_us"] if m["wall_us"] > 0 else 0.0
        c_spd = r["cpu_us"] / m["cpu_us"] if m["cpu_us"] > 0 else 0.0
        if m["scale"] == "1":
            wall_ratios_1x.append(w_spd)
        else:
            wall_ratios_2x.append(w_spd)
        if c_spd > 0:
            cpu_ratios.append(c_spd)
        print(
            f"{m['label']:<18} {m['res']:>10} {m['shapes']:>6} | "
            f"{m['wall_us'] / 1000.0:>8.3f} {r['wall_us'] / 1000.0:>9.3f} {w_spd:>7.2f}x | "
            f"{m['cpu_us'] / 1000.0:>8.3f} {r['cpu_us'] / 1000.0:>8.3f} {c_spd:>7.2f}x"
        )

    print("-" * len(hdr))
    print(
        f"Geometric mean speedup (Metal over Raylib): "
        f"1x wall = {geomean(wall_ratios_1x):.2f}x | "
        f"2x Retina wall = {geomean(wall_ratios_2x):.2f}x | "
        f"CPU time = {geomean(cpu_ratios):.2f}x\n"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
