#!/usr/bin/env python3
"""
Sun and moon for markee: today's sunrise, sunset, day length and moon phase.

The left of the display shows the moon as it looks tonight. The right shows
sunrise and sunset in your computer's time zone, how long the day is, and a
bar that fills as the day goes by (empty before sunrise, full after sunset).

Everything is computed locally from your latitude and longitude with the
standard sunrise equation; nothing is sent over the network except to markee.
Near the poles it shows MIDNIGHT SUN or POLAR NIGHT instead of times.

Zero external Python dependencies (stdlib only).

Usage:
  python3 examples/sky.py --lat 51.48 --lon 0.0         # Greenwich
  python3 examples/sky.py --lat -33.87 --lon 151.21     # Sydney
"""

import argparse
import json
import os
import sys
import time
import urllib.error
import urllib.request
import math
from datetime import datetime
from typing import Any, Dict, List, Optional, Tuple

SYNODIC_MONTH = 29.530588853  # days from new moon to new moon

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


def julian(ts: float) -> float:
    return ts / 86400.0 + 2440587.5


def unix(jd: float) -> float:
    return (jd - 2440587.5) * 86400.0


def sun_times(lat: float, lon: float, day: datetime) -> Tuple[str, Optional[float], Optional[float]]:
    """("normal", sunrise, sunset) as Unix times for the local date of day, or ("day"/"night", None, None)."""
    noon = day.replace(hour=12, minute=0, second=0, microsecond=0).timestamp()
    n = round(julian(noon) - 2451545.0 + lon / 360.0)  # the solar noon nearest local noon
    j_star = n - lon / 360.0
    m = math.radians((357.5291 + 0.98560028 * j_star) % 360)
    c = 1.9148 * math.sin(m) + 0.02 * math.sin(2 * m) + 0.0003 * math.sin(3 * m)
    lam = math.radians((math.degrees(m) + c + 180 + 102.9372) % 360)
    transit = 2451545.0 + j_star + 0.0053 * math.sin(m) - 0.0069 * math.sin(2 * lam)
    dec = math.asin(math.sin(lam) * math.sin(math.radians(23.4397)))
    phi = math.radians(lat)
    cos_w = (math.sin(math.radians(-0.833)) - math.sin(phi) * math.sin(dec)) / (math.cos(phi) * math.cos(dec))
    if cos_w < -1:
        return "day", None, None
    if cos_w > 1:
        return "night", None, None
    w = math.degrees(math.acos(cos_w)) / 360.0
    return "normal", unix(transit - w), unix(transit + w)


def moon_age(ts: float) -> float:
    """Days since the last new moon (0 = new, ~14.8 = full)."""
    return (julian(ts) - 2451550.1) % SYNODIC_MONTH


def moon_ops(age: float, southern: bool, x0: int = 1, y0: int = 2, size: int = 12) -> List[Dict[str, Any]]:
    """The moon pixel by pixel: the terminator is an ellipse whose width follows the phase."""
    k = math.cos(2 * math.pi * age / SYNODIC_MONTH)
    waxing = age < SYNODIC_MONTH / 2
    r = size / 2
    ops = []
    for py in range(size):
        for px in range(size):
            x, y = (px + 0.5 - r) / r, (py + 0.5 - r) / r
            if x * x + y * y > 1.0:
                continue
            s = math.sqrt(1 - y * y)
            xs = -x if southern else x  # seen from the south, the moon is flipped
            lit = xs > k * s if waxing else xs < -k * s
            ops.append({"op": "pixel", "x": x0 + px, "y": y0 + py, "color": "#f0e8c8" if lit else "#262a33"})
    return ops


def build_ops(lat: float, lon: float, now: datetime, w: int) -> List[Dict[str, Any]]:
    kind, rise, sset = sun_times(lat, lon, now)
    ops: List[Dict[str, Any]] = [{"op": "clear"}] + moon_ops(moon_age(now.timestamp()), lat < 0)
    ops.append({"op": "oval", "x": 16, "y": 1, "w": 5, "h": 5, "fill": "#ffc23a"})
    if kind != "normal":
        label = "MIDNIGHT SUN" if kind == "day" else "POLAR NIGHT"
        ops.append({"op": "text", "x": 23, "y": 1, "text": label, "font": "3x5", "color": "#ffc23a"})
        ops.append({"op": "progress", "x": 16, "y": 14, "w": w - 18, "h": 2, "value": 1.0 if kind == "day" else 0.0,
                    "color": "#ffb000"})
        return ops
    hm = lambda t: datetime.fromtimestamp(t).strftime("%H:%M")
    length = int(sset - rise) // 60
    done = min(1.0, max(0.0, (now.timestamp() - rise) / (sset - rise)))
    ops += [
        {"op": "text", "x": 23, "y": 1, "text": f"{hm(rise)}-{hm(sset)}", "font": "3x5", "color": "#ffc23a"},
        {"op": "text", "x": 16, "y": 8, "text": f"DAY {length // 60}H{length % 60:02d}M", "font": "3x5",
         "color": "#9aa4b0"},
        {"op": "progress", "x": 16, "y": 14, "w": w - 18, "h": 2, "value": done, "color": "#ffb000"},
    ]
    return ops


def center_band(ops: List[Dict[str, Any]], h: int) -> List[Dict[str, Any]]:
    """Move a layout made for a 16-row display to the vertical middle of a taller one."""
    top = max(0, (h - 16) // 2)
    for op in ops:
        if "y" in op:
            op["y"] += top
        if "clip" in op:
            op["clip"][1] += top
    return ops


def main() -> int:
    parser = argparse.ArgumentParser(description="Show sunrise, sunset and the moon phase on markee")
    parser.add_argument("--lat", type=float, required=True, help="Latitude in degrees, north positive")
    parser.add_argument("--lon", type=float, required=True, help="Longitude in degrees, east positive")
    parser.add_argument("--once", action="store_true", help="Draw once and exit")
    parser.add_argument("--url", default=default_url(), help="markee base URL")
    parser.add_argument("--token", default=os.environ.get("MARKEE_TOKEN"), help="Optional markee Bearer token")
    args = parser.parse_args()
    if not -90 <= args.lat <= 90 or not -180 <= args.lon <= 180:
        parser.error("--lat must be -90..90 and --lon -180..180")

    client = MarkeeClient(args.url, args.token)
    try:
        w, h = client.display_size()
        while True:
            client.draw(center_band(build_ops(args.lat, args.lon, datetime.now(), w), h))
            if args.once:
                return 0
            time.sleep(60 - time.time() % 60)  # redraw on the minute
    except KeyboardInterrupt:
        print("\nStopped.")
    except (urllib.error.URLError, OSError, ValueError) as exc:
        print(f"Error: cannot reach markee at {args.url} ({exc})", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
