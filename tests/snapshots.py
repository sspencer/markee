#!/usr/bin/env python3
"""Render deterministic visual snapshots of markee (shapes, cases, fonts, widgets, Lua applets).

Uses ./markee --headless --fake-time and GET /frame?rendered=1 (zero external dependencies).
Writes PNGs + an index.html contact sheet into build/snapshots/ by default.

Usage:
    python3 tests/snapshots.py                     # render to build/snapshots/
    python3 tests/snapshots.py -o /tmp/snaps       # render to custom dir
    python3 tests/snapshots.py --check /tmp/base   # fail if any PNG differs from baseline
"""

import argparse
import hashlib
import html
import sys
from pathlib import Path

TESTS_DIR = Path(__file__).resolve().parent
if str(TESTS_DIR) not in sys.path:
    sys.path.insert(0, str(TESTS_DIR))

from test_e2e import MARKEE_BIN, MarkeeInstance, _png_size  # noqa: E402

PIXEL_SHAPES = (
    "square",
    "circle",
    "smd",
    "bulb",
    "lcd",
    "vfd",
    "incandescent",
    "plasma",
    "crt",
    "flipdot",
)

CASE_THEMES = ("white", "charcoal", "orange", "retro")

TEST_CARD_OPS = [
    {"op": "clear", "color": "#05070c"},
    {"op": "rect", "x": 1, "y": 1, "w": 6, "h": 14, "fill": "#ff2222"},
    {"op": "rect", "x": 8, "y": 1, "w": 6, "h": 14, "fill": "#22ee44"},
    {"op": "rect", "x": 15, "y": 1, "w": 6, "h": 14, "fill": "#3377ff"},
    {"op": "text", "x": 24, "y": 4, "text": "MARKEE", "font": "medium", "color": "#ffcc00"},
    {"op": "icon", "name": "check", "x": 63, "y": 4, "color": "#00ffaa"},
]

SCENE_OPS = {
    "fonts_small_medium": [
        {"op": "clear", "color": "#000000"},
        {"op": "text", "x": 1, "y": 1, "text": "SMALL 0123456789", "font": "small", "color": "#88ccff"},
        {"op": "text", "x": 1, "y": 7, "text": "MEDIUM 5x7!", "font": "medium", "color": "#ffdd55"},
    ],
    "fonts_prop_large": [
        {"op": "clear", "color": "#000000"},
        {"op": "text", "x": 1, "y": 0, "text": "Prop fgjpqy", "font": "prop", "color": "#66ff99"},
        {"op": "text", "x": 1, "y": 5, "text": "LARGE", "font": "large", "color": "#ff6644"},
    ],
    "widgets_icons": [
        {"op": "gradient", "x": 0, "y": 0, "w": 72, "h": 16, "from": "#0a1020", "to": "#1a0a18"},
        {"op": "icon", "name": "heart", "x": 2, "y": 1, "color": "#ff3366"},
        {"op": "icon", "name": "star", "x": 12, "y": 1, "color": "#ffdd22"},
        {"op": "icon", "name": "bell", "x": 22, "y": 1, "color": "#44ccff"},
        {"op": "sparkline", "x": 34, "y": 1, "w": 36, "h": 7, "values": [2, 5, 3, 8, 6, 10, 7, 9], "color": "#33ff99"},
        {"op": "progress", "x": 2, "y": 11, "w": 68, "h": 4, "value": 0.68, "color": "#ff8822", "bg": "#222233"},
    ],
}

LUA_APPLETS = (
    ("applet_clock", "/run?app=clock&24h=1", 1000),
    ("applet_life", "/run?app=life", 600),
    ("applet_plasma", "/run?app=plasma", 500),
    ("applet_sky", "/run?app=sky&lat=45.52&lon=-122.68", 500),
    ("applet_pomodoro", "/run?app=pomodoro", 1000),
)


def _save_rendered(mk: MarkeeInstance, out_dir: Path, name: str) -> tuple[str, int, int, bytes]:
    st, png = mk.request("GET", "/frame?rendered=1")
    if st != 200:
        raise RuntimeError(f"{name}: GET /frame?rendered=1 failed with HTTP {st}")
    w, h = _png_size(png)
    (out_dir / f"{name}.png").write_bytes(png)
    return name, w, h, png


def generate_snapshots(out_dir: Path) -> list[tuple[str, int, int, bytes]]:
    if not MARKEE_BIN.exists():
        raise FileNotFoundError(f"{MARKEE_BIN} not found; run 'make' first")
    out_dir.mkdir(parents=True, exist_ok=True)
    results: list[tuple[str, int, int, bytes]] = []

    # 1. All 10 pixel shapes (one fast headless instance per shape)
    for shape in PIXEL_SHAPES:
        with MarkeeInstance(
            "--no-config", "--port", "0", "--fake-time",
            "--shape", shape, "--case", "charcoal", "--zoom", "1.0", "--dpi", "110",
        ) as mk:
            st, _ = mk.json("POST", "/draw", TEST_CARD_OPS)
            assert st == 200, f"draw failed for shape {shape}: HTTP {st}"
            results.append(_save_rendered(mk, out_dir, f"shape_{shape}"))

    # 2. All 4 case themes
    for theme in CASE_THEMES:
        with MarkeeInstance(
            "--no-config", "--port", "0", "--fake-time",
            "--shape", "circle", "--case", theme, "--zoom", "1.0", "--dpi", "110",
        ) as mk:
            st, _ = mk.json("POST", "/draw", TEST_CARD_OPS)
            assert st == 200, f"draw failed for case {theme}: HTTP {st}"
            results.append(_save_rendered(mk, out_dir, f"case_{theme}"))

    # 3. Fonts, widgets, icons, and ticked Lua applets (shared instance)
    with MarkeeInstance(
        "--no-config", "--port", "0", "--fake-time",
        "--shape", "square", "--case", "charcoal", "--zoom", "1.0", "--dpi", "110",
    ) as mk:
        for name, ops in SCENE_OPS.items():
            st, _ = mk.json("POST", "/draw", ops)
            assert st == 200, f"draw failed for {name}: HTTP {st}"
            results.append(_save_rendered(mk, out_dir, name))

        for name, run_path, tick_ms in LUA_APPLETS:
            st, _ = mk.request("POST", run_path)
            assert st == 200, f"{run_path} failed: HTTP {st}"
            st, _ = mk.json("POST", f"/debug/tick?ms={tick_ms}")
            assert st == 200, f"/debug/tick failed for {name}: HTTP {st}"
            results.append(_save_rendered(mk, out_dir, name))

    # Write a lightweight HTML gallery for quick browser inspection
    cards = "\n".join(
        f'<figure><img src="{html.escape(name)}.png" width="{w}" height="{h}" alt="{html.escape(name)}">'
        f"<figcaption>{html.escape(name)} ({w}x{h})</figcaption></figure>"
        for name, w, h, _ in results
    )
    (out_dir / "index.html").write_text(
        "<!doctype html><meta charset=utf-8><title>markee snapshots</title>"
        "<style>body{background:#181a1f;color:#e5e7eb;font-family:system-ui,sans-serif;margin:24px}"
        ".grid{display:grid;grid-template-columns:repeat(auto-fill,minmax(360px,1fr));gap:16px}"
        "figure{margin:0;padding:12px;background:#22262e;border-radius:8px;text-align:center}"
        "img{max-width:100%;height:auto;display:block;margin:0 auto 8px}"
        "figcaption{font-size:12px;color:#9ca3af}</style>"
        f"<h1>markee visual snapshots ({len(results)})</h1><div class=grid>{cards}</div>\n",
        encoding="utf-8",
    )
    return results


def main() -> int:
    ap = argparse.ArgumentParser(description="Generate markee visual snapshot gallery.")
    ap.add_argument("-o", "--out", type=Path, default=TESTS_DIR.parent / "build" / "snapshots",
                    help="Output directory (default: build/snapshots)")
    ap.add_argument("--check", type=Path, default=None,
                    help="Compare generated PNGs against a baseline directory")
    args = ap.parse_args()

    results = generate_snapshots(args.out)
    print(f"Generated {len(results)} snapshots in {args.out} (gallery: {args.out / 'index.html'})")

    if args.check is not None:
        mismatches: list[str] = []
        for name, _w, _h, png in results:
            base = args.check / f"{name}.png"
            if not base.exists():
                mismatches.append(f"{name}.png: missing in baseline {args.check}")
                continue
            base_bytes = base.read_bytes()
            if base_bytes != png:
                h_new = hashlib.sha256(png).hexdigest()[:12]
                h_old = hashlib.sha256(base_bytes).hexdigest()[:12]
                mismatches.append(f"{name}.png: differs (new={h_new}, baseline={h_old})")
        if mismatches:
            for m in mismatches:
                print(f"[DIFF] {m}", file=sys.stderr)
            return 1
        print(f"[PASS] All {len(results)} snapshots match baseline {args.check}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
