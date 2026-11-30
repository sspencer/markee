#!/usr/bin/env python3
"""
Conway's Game of Life for markee, streamed as raw frames.

Every cell is one LED. New cells light up bright, long-lived cells drift
through the colors, and dead cells leave a fading trail. The grid wraps
around at the edges, and when the pattern dies out or settles into a loop
a fresh random soup is sown.

Frames go to PUT /frame.rgb over one keep-alive connection, which is the
fastest way to drive markee pixel by pixel.

Zero external Python dependencies (stdlib only).

Usage:
  python3 examples/life.py                   # 15 generations per second
  python3 examples/life.py --rate 30 --density 0.25
  python3 examples/life.py --seconds 60 --seed 42
"""

import argparse
import colorsys
import http.client
import json
import os
import random
import sys
import time
import urllib.parse
from collections import deque
from typing import Dict, Optional


def default_url() -> str:
    if os.environ.get("MARKEE_URL"):
        return os.environ["MARKEE_URL"].rstrip("/")
    host = os.environ.get("MARKEE_HOST", "127.0.0.1")
    port = os.environ.get("MARKEE_PORT", "7433")
    return f"http://{host}:{port}"


class FrameStream:
    """One keep-alive HTTP connection for GET /info and PUT /frame.rgb."""

    def __init__(self, base_url: str, token: Optional[str]):
        u = urllib.parse.urlsplit(base_url)
        cls = http.client.HTTPSConnection if u.scheme == "https" else http.client.HTTPConnection
        self.conn = cls(u.hostname or "127.0.0.1", u.port, timeout=5.0)
        self.headers: Dict[str, str] = {"Authorization": f"Bearer {token}"} if token else {}

    def call(self, method: str, path: str, body: Optional[bytes] = None) -> bytes:
        self.conn.request(method, path, body=body, headers=self.headers)
        resp = self.conn.getresponse()
        data = resp.read()
        if resp.status >= 400:
            raise OSError(f"{method} {path}: HTTP {resp.status} {data[:200]!r}")
        return data


def step(cells: bytearray, w: int, h: int) -> bytearray:
    out = bytearray(w * h)
    for y in range(h):
        up, row, down = ((y - 1) % h) * w, y * w, ((y + 1) % h) * w
        for x in range(w):
            l, r = (x - 1) % w, (x + 1) % w
            n = (cells[up + l] + cells[up + x] + cells[up + r] + cells[row + l] + cells[row + r]
                 + cells[down + l] + cells[down + x] + cells[down + r])
            if n == 3 or (n == 2 and cells[row + x]):
                out[row + x] = 1
    return out


def main() -> int:
    parser = argparse.ArgumentParser(description="Conway's Game of Life on markee")
    parser.add_argument("--rate", type=float, default=15.0, help="Generations per second, 1..60 (default: 15)")
    parser.add_argument("--density", type=float, default=0.33, help="Share of live cells in a new soup (default: 0.33)")
    parser.add_argument("--seconds", type=float, default=0.0, help="Stop after this many seconds (default: run forever)")
    parser.add_argument("--seed", type=int, help="Random seed, for a repeatable run")
    parser.add_argument("--url", default=default_url(), help="markee base URL")
    parser.add_argument("--token", default=os.environ.get("MARKEE_TOKEN"), help="Optional markee Bearer token")
    args = parser.parse_args()
    if not 1.0 <= args.rate <= 60.0:
        parser.error("--rate must be 1..60")
    if not 0.0 < args.density < 1.0:
        parser.error("--density must be between 0 and 1")

    stream = FrameStream(args.url, args.token)
    try:
        info = json.loads(stream.call("GET", "/info"))
    except (OSError, ValueError, http.client.HTTPException) as exc:
        print(f"Error: cannot reach markee at {args.url} ({exc})", file=sys.stderr)
        return 1
    w, h = int(info.get("width", 72)), int(info.get("height", 16))

    rng = random.Random(args.seed)
    cells = bytearray(w * h)
    age = [0] * (w * h)
    heat = [0.0] * (w * h)  # brightness: 1 while alive, fades after death
    hue = [0.0] * (w * h)
    seen: deque = deque(maxlen=48)  # recent states, to spot loops

    def sow() -> None:
        for i in range(w * h):
            cells[i] = 1 if rng.random() < args.density else 0
            age[i] = 0
        seen.clear()

    sow()
    base_hue = rng.random()
    start = time.monotonic()
    gen = 0
    try:
        while not args.seconds or time.monotonic() - start < args.seconds:
            frame = bytearray(w * h * 3)
            for i in range(w * h):
                if cells[i]:
                    age[i] += 1
                    heat[i] = 1.0
                    hue[i] = (base_hue + min(age[i], 60) * 0.012) % 1.0
                else:
                    age[i] = 0
                    heat[i] *= 0.72
                v = heat[i]
                if v > 0.03:
                    # Newborn cells are almost white; older ones are fully saturated.
                    sat = 0.25 if age[i] == 1 else 0.9
                    r, g, b = colorsys.hsv_to_rgb(hue[i], sat, v if cells[i] else v * 0.6)
                    frame[i * 3:i * 3 + 3] = bytes((int(r * 255), int(g * 255), int(b * 255)))
            stream.call("PUT", "/frame.rgb", bytes(frame))

            state = bytes(cells)
            if sum(cells) < 3 or state in seen:
                sow()
                base_hue = (base_hue + 0.3) % 1.0
            else:
                seen.append(state)
                cells = step(cells, w, h)
            base_hue = (base_hue + 0.001) % 1.0
            gen += 1
            time.sleep(max(0.0, start + gen / args.rate - time.monotonic()))
    except KeyboardInterrupt:
        print("\nStopped.")
    except (OSError, http.client.HTTPException) as exc:
        print(f"markee request failed: {exc}", file=sys.stderr)
        return 1
    finally:
        stream.conn.close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
