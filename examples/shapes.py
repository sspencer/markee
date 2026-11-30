#!/usr/bin/env python3
"""
Random shapes applet for markee.

Clears the display, then adds randomly placed rectangles (sometimes rounded)
and ovals, each with a random fill and outline color, at a steady rate until
the requested number of shapes has been drawn. Each shape lands on top of
the ones before it.

Zero external Python dependencies (stdlib only).

Usage:
  python3 examples/shapes.py                       # 25 shapes, 10 per second
  python3 examples/shapes.py --count 500 --rate 60
"""

import argparse
import colorsys
import json
import os
import random
import sys
import time
import urllib.error
import urllib.request
from typing import Any, Dict, Optional, Tuple


def default_url() -> str:
    if os.environ.get("MARKEE_URL"):
        return os.environ["MARKEE_URL"].rstrip("/")
    host = os.environ.get("MARKEE_HOST", "127.0.0.1")
    port = os.environ.get("MARKEE_PORT", "7433")
    return f"http://{host}:{port}"


def request(base_url: str, token: Optional[str], path: str, payload: Any = None) -> Any:
    headers = {"Authorization": f"Bearer {token}"} if token else {}
    data = None
    if payload is not None:
        headers["Content-Type"] = "application/json"
        data = json.dumps(payload).encode("utf-8")
    req = urllib.request.Request(f"{base_url}{path}", data=data, headers=headers,
                                 method="POST" if data is not None else "GET")
    with urllib.request.urlopen(req, timeout=5.0) as resp:
        return json.loads(resp.read().decode("utf-8") or "null")


def int_in_range(lo: int, hi: int):
    def parse(text: str) -> int:
        try:
            value = int(text)
        except ValueError:
            raise argparse.ArgumentTypeError(f"must be a whole number {lo}..{hi}") from None
        if not lo <= value <= hi:
            raise argparse.ArgumentTypeError(f"must be {lo}..{hi}, got {value}")
        return value
    return parse


def random_color(rng: random.Random) -> str:
    # Full saturation and brightness look best on an LED matrix; vary only the hue.
    r, g, b = colorsys.hsv_to_rgb(rng.random(), 1.0, 1.0)
    return f"#{int(r * 255):02x}{int(g * 255):02x}{int(b * 255):02x}"


def random_shape(rng: random.Random, size: Tuple[int, int]) -> Dict[str, Any]:
    w, h = size
    sw = rng.randint(3, max(3, w // 3))
    sh = rng.randint(3, max(3, h))
    shape: Dict[str, Any] = {
        "op": rng.choice(("rect", "oval")),
        "x": rng.randint(-sw // 2, w - sw // 2),  # may hang off an edge; markee clips it
        "y": rng.randint(-sh // 2, h - sh // 2),
        "w": sw,
        "h": sh,
    }
    shape["fill"] = random_color(rng)
    shape["color"] = random_color(rng)

    if shape["op"] == "rect" and rng.random() < 0.4:
        shape["radius"] = rng.randint(1, 3)
    return shape


def main() -> int:
    parser = argparse.ArgumentParser(description="Draw random colored rects and ovals on markee")
    parser.add_argument("--count", type=int_in_range(1, 1000), default=25,
                        help="Number of shapes to draw, 1..1000 (default: 25)")
    parser.add_argument("--rate", type=int_in_range(1, 60), default=10,
                        help="Shapes per second, 1..60 (default: 10)")
    parser.add_argument("--url", default=default_url(), help="markee base URL")
    parser.add_argument("--token", default=os.environ.get("MARKEE_TOKEN"), help="Optional markee Bearer token")
    args = parser.parse_args()

    try:
        info = request(args.url, args.token, "/info")
        size = (int(info.get("width", 72)), int(info.get("height", 16)))
        request(args.url, args.token, "/draw", [{"op": "clear"}])
    except (urllib.error.URLError, OSError, ValueError) as exc:
        print(f"Error: cannot reach markee at {args.url} ({exc})", file=sys.stderr)
        return 1

    rng = random.Random()
    start = time.monotonic()
    try:
        for i in range(args.count):
            # Schedule against the start time so request latency doesn't slow the rate.
            delay = start + i / args.rate - time.monotonic()
            if delay > 0:
                time.sleep(delay)
            request(args.url, args.token, "/draw", [random_shape(rng, size)])
    except KeyboardInterrupt:
        print("\nStopped.")
    except (urllib.error.URLError, OSError) as exc:
        print(f"markee request failed: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
