#!/usr/bin/env python3
"""
A big seven-segment clock for markee, like an old LED alarm clock.

Hours and minutes fill the display in a seven-segment font, with faint unlit
segments behind them and a colon that blinks every second. In 12-hour mode a
small dot after the time means PM (no dot for AM).

Click the display, press Space or Enter in the markee window, or tap the
bezel to switch to the next color: red, green, amber, blue, white.

Zero external Python dependencies (stdlib only).

Usage:
  python3 examples/led_clock.py
  python3 examples/led_clock.py --24h --color green
"""

import argparse
import json
import os
import sys
import time
import urllib.error
import urllib.request
import threading
from datetime import datetime
from typing import Any, Dict, List, Optional, Tuple

COLORS = {"red": "#ff2a1a", "green": "#22ff44", "amber": "#ffb000", "blue": "#2a7dff", "white": "#d8dce0"}
DIGITS = {"0": "abcdef", "1": "bc", "2": "abdeg", "3": "abcdg", "4": "bcfg", "5": "acdfg", "6": "acdefg",
          "7": "abc", "8": "abcdefg", "9": "abcdfg", " ": ""}

def default_url() -> str:
    if os.environ.get("MARKEE_URL"):
        return os.environ["MARKEE_URL"].rstrip("/")
    host = os.environ.get("MARKEE_HOST", "127.0.0.1")
    port = os.environ.get("MARKEE_PORT", "7433")
    return f"http://{host}:{port}"


class MarkeeClient:
    def __init__(self, base_url: str, token: Optional[str]):
        self.base_url = base_url.rstrip("/")
        self.token = token

    def request(self, path: str, payload: Any = None, timeout: float = 5.0) -> Any:
        headers = {"Authorization": f"Bearer {self.token}"} if self.token else {}
        data = None
        if payload is not None:
            headers["Content-Type"] = "application/json"
            data = json.dumps(payload).encode("utf-8")
        req = urllib.request.Request(f"{self.base_url}{path}", data=data, headers=headers,
                                     method="POST" if data is not None else "GET")
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            return json.loads(resp.read().decode("utf-8") or "null")

    def display_size(self) -> Tuple[int, int]:
        info = self.request("/info")
        return int(info.get("width", 72)), int(info.get("height", 16))

    def draw(self, ops: List[Dict[str, Any]], transition: Optional[str] = None) -> None:
        self.request(f"/draw?transition={transition}" if transition else "/draw", ops)


def dim(color: str, k: float = 0.12) -> str:
    r, g, b = (int(color[i:i + 2], 16) for i in (1, 3, 5))
    return "#%02x%02x%02x" % (round(r * k), round(g * k), round(b * k))


class Layout:
    """Digit size and positions that fit the display: d d : d d (PM dot)."""

    def __init__(self, w: int, h: int):
        self.t = max(1, round(h / 8))           # segment thickness
        self.gap = self.t + 1
        self.dh = h
        fixed = 5 * self.gap + 2 * self.t       # 3 digit gaps, colon gaps, colon and PM dot
        self.dw = min((w - fixed) // 4, round(h * 0.65))
        if self.dw < 3 or h < 5:
            raise ValueError(f"a {w}x{h} display is too small for the clock")
        total = 4 * self.dw + fixed
        x = (w - total) // 2
        self.digit_x = [x, x + self.dw + self.gap]
        self.colon_x = self.digit_x[1] + self.dw + self.gap
        x3 = self.colon_x + self.t + self.gap
        self.digit_x += [x3, x3 + self.dw + self.gap]
        self.dot_x = self.digit_x[3] + self.dw + self.gap

    def segments(self, x: int) -> Dict[str, Tuple[int, int, int, int]]:
        t, w, h = self.t, self.dw, self.dh
        m = (h - t) // 2
        return {
            "a": (x + t, 0, w - 2 * t, t), "g": (x + t, m, w - 2 * t, t), "d": (x + t, h - t, w - 2 * t, t),
            "f": (x, t, t, m - t), "b": (x + w - t, t, t, m - t),
            "e": (x, m + t, t, h - 2 * t - m), "c": (x + w - t, m + t, t, h - 2 * t - m),
        }


def build_ops(lay: Layout, now: datetime, h24: bool, color: str, colon_on: bool) -> List[Dict[str, Any]]:
    off = dim(color)
    hour = now.hour if h24 else (now.hour % 12 or 12)
    text = f"{hour:02d}{now.minute:02d}" if h24 else f"{hour:2d}{now.minute:02d}"  # 12h: no leading zero
    ops: List[Dict[str, Any]] = [{"op": "clear"}]
    for ch, x in zip(text, lay.digit_x):
        for name, (sx, sy, sw, sh) in lay.segments(x).items():
            ops.append({"op": "rect", "x": sx, "y": sy, "w": sw, "h": sh, "fill": color if name in DIGITS[ch] else off})
    t = lay.t
    for cy in (round(lay.dh * 0.3) - t // 2, round(lay.dh * 0.7) - t // 2):
        ops.append({"op": "rect", "x": lay.colon_x, "y": cy, "w": t, "h": t, "fill": color if colon_on else off})
    if not h24:
        ops.append({"op": "rect", "x": lay.dot_x, "y": lay.dh - t, "w": t, "h": t,
                    "fill": color if now.hour >= 12 else off})
    return ops


def watch_presses(client: MarkeeClient, pressed: threading.Event) -> None:
    """Long-poll /events and set pressed on every click or button press."""
    since = int(client.request("/events?since=0").get("last_id", 0))  # ignore presses from before we started
    while True:
        try:
            reply = client.request(f"/events?since={since}&wait=5000", timeout=10)
        except (urllib.error.URLError, OSError, ValueError):
            time.sleep(1)
            continue
        since = int(reply.get("last_id", since))
        if any(e.get("type") in ("button", "click") and e.get("detail") != "countdown_done"
               for e in reply.get("events", [])):
            pressed.set()


def main() -> int:
    parser = argparse.ArgumentParser(description="Big seven-segment LED clock for markee")
    parser.add_argument("--24h", dest="h24", action="store_true", help="24-hour time (default: 12-hour with a PM dot)")
    parser.add_argument("--color", choices=list(COLORS), default="red", help="Starting color (default: red)")
    parser.add_argument("--url", default=default_url(), help="markee base URL")
    parser.add_argument("--token", default=os.environ.get("MARKEE_TOKEN"), help="Optional markee Bearer token")
    args = parser.parse_args()

    client = MarkeeClient(args.url, args.token)
    try:
        lay = Layout(*client.display_size())
    except (urllib.error.URLError, OSError) as exc:
        print(f"Error: cannot reach markee at {args.url} ({exc})", file=sys.stderr)
        return 1
    except ValueError as exc:
        print(f"Error: {exc}", file=sys.stderr)
        return 1

    names = list(COLORS)
    color_i = names.index(args.color)
    pressed = threading.Event()
    threading.Thread(target=watch_presses, args=(client, pressed), daemon=True).start()
    print("Click the display (or press Space) to change color. Ctrl-C quits.")
    try:
        while True:
            if pressed.is_set():
                pressed.clear()
                color_i = (color_i + 1) % len(names)
            now = time.time()
            colon_on = now % 1 < 0.5
            client.draw(build_ops(lay, datetime.fromtimestamp(now), args.h24, COLORS[names[color_i]], colon_on))
            pressed.wait(0.5 - now % 0.5)  # wake on the next half second, or at once on a click
    except KeyboardInterrupt:
        print("\nStopped.")
    except (urllib.error.URLError, OSError) as exc:
        print(f"markee request failed: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
