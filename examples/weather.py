#!/usr/bin/env python3
"""
Weather applet for markee.

Shows the weather for one place from Open-Meteo (free, no API key or account):
  - Left: a condition picture drawn from shapes (sun, moon, clouds, rain,
    snow, storm, fog)
  - Middle: the temperature, colored from icy blue to hot red, and a
    one-word condition
  - Right: the temperature for the next 12 hours as a sparkline, over bars
    for the chance of rain each hour

Zero external Python dependencies (stdlib only).

Usage:
  python3 examples/weather.py --city "San Francisco"
  python3 examples/weather.py --city Oslo --units c
  python3 examples/weather.py --lat 51.51 --lon -0.13 --interval 600
"""

import argparse
import json
import os
import sys
import time
import urllib.error
import urllib.parse
import urllib.request
from typing import Any, Dict, List, Optional, Tuple

FORECAST_URL = "https://api.open-meteo.com/v1/forecast"
GEOCODE_URL = "https://geocoding-api.open-meteo.com/v1/search"
HOURS = 13  # now plus the next 12 hours

# Temperature (Celsius) -> color stops, interpolated in between.
TEMP_STOPS = [(-10, (80, 140, 255)), (0, (120, 220, 255)), (12, (120, 255, 140)),
              (22, (255, 220, 60)), (30, (255, 140, 30)), (38, (255, 50, 30))]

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


def get_json(url: str, params: Dict[str, Any]) -> Any:
    req = urllib.request.Request(f"{url}?{urllib.parse.urlencode(params)}",
                                 headers={"User-Agent": "markee-weather-example"})
    with urllib.request.urlopen(req, timeout=10.0) as resp:
        return json.loads(resp.read().decode("utf-8"))


def geocode(city: str) -> Tuple[float, float, str]:
    found = get_json(GEOCODE_URL, {"name": city, "count": 1, "language": "en", "format": "json"})
    results = found.get("results") or []
    if not results:
        raise ValueError(f"no place called {city!r} found")
    top = results[0]
    return float(top["latitude"]), float(top["longitude"]), str(top.get("name", city))


def fetch(lat: float, lon: float, units: str) -> Dict[str, Any]:
    data = get_json(FORECAST_URL, {
        "latitude": lat, "longitude": lon, "timezone": "auto", "forecast_days": 2,
        "current": "temperature_2m,weather_code,is_day",
        "hourly": "temperature_2m,precipitation_probability",
        "temperature_unit": "fahrenheit" if units == "f" else "celsius",
    })
    cur, hourly = data["current"], data["hourly"]
    # Hourly series start at midnight; begin at the current hour.
    times = hourly["time"]
    hour = cur["time"][:13] + ":00"
    start = times.index(hour) if hour in times else 0
    return {
        "temp": float(cur["temperature_2m"]),
        "code": int(cur["weather_code"]),
        "day": bool(cur.get("is_day", 1)),
        "temps": [float(t) for t in hourly["temperature_2m"][start:start + HOURS] if t is not None],
        "rain": [int(p or 0) for p in hourly["precipitation_probability"][start:start + HOURS]],
    }


def condition(code: int) -> Tuple[str, str]:
    """WMO weather code -> (picture, label)."""
    if code == 0:
        return "clear", "CLEAR"
    if code in (1, 2):
        return "partly", "PARTLY"
    if code in (45, 48):
        return "fog", "FOG"
    if 51 <= code <= 67 or 80 <= code <= 82:
        return "rain", "RAIN"
    if 71 <= code <= 77 or code in (85, 86):
        return "snow", "SNOW"
    if code >= 95:
        return "storm", "STORM"
    return "cloud", "CLOUDY"


def temp_color(temp: float, units: str) -> str:
    c = (temp - 32) * 5 / 9 if units == "f" else temp
    lo_t, lo_c = TEMP_STOPS[0]
    if c <= lo_t:
        rgb = lo_c
    else:
        rgb = TEMP_STOPS[-1][1]
        for (t0, c0), (t1, c1) in zip(TEMP_STOPS, TEMP_STOPS[1:]):
            if c <= t1:
                f = (c - t0) / (t1 - t0)
                rgb = tuple(round(a + (b - a) * f) for a, b in zip(c0, c1))
                break
    return "#%02x%02x%02x" % tuple(rgb)


def cloud(x: int, y: int, color: str) -> List[Dict[str, Any]]:
    return [
        {"op": "oval", "x": x, "y": y + 3, "w": 6, "h": 5, "fill": color},
        {"op": "oval", "x": x + 3, "y": y, "w": 7, "h": 7, "fill": color},
        {"op": "oval", "x": x + 7, "y": y + 2, "w": 6, "h": 6, "fill": color},
        {"op": "rect", "x": x + 2, "y": y + 5, "w": 9, "h": 3, "fill": color},
    ]


def sun(cx: int, cy: int, r: int) -> List[Dict[str, Any]]:
    ops: List[Dict[str, Any]] = [{"op": "oval", "x": cx - r, "y": cy - r, "w": 2 * r + 1, "h": 2 * r + 1,
                                  "fill": "#ffd23c"}]
    for dx, dy in ((1, 0), (-1, 0), (0, 1), (0, -1), (1, 1), (1, -1), (-1, 1), (-1, -1)):
        d = r + 1 if dx and dy else r + 2  # diagonals sit closer so the rays look round
        ops.append({"op": "line", "x1": cx + dx * d, "y1": cy + dy * d,
                    "x2": cx + dx * (d + 1), "y2": cy + dy * (d + 1), "color": "#ffb000"})
    return ops


def moon(x: int, y: int, size: int) -> List[Dict[str, Any]]:
    return [{"op": "oval", "x": x, "y": y, "w": size, "h": size, "fill": "#f0e6b0"},
            {"op": "oval", "x": x + size // 3, "y": y - size // 5, "w": size, "h": size, "fill": "black"}]


def picture(kind: str, day: bool) -> List[Dict[str, Any]]:
    if kind == "clear":
        return sun(7, 7, 3) if day else moon(2, 2, 11)
    if kind == "partly":
        return (sun(10, 4, 2) if day else moon(7, 0, 7)) + cloud(0, 6, "#c8d0dc")
    if kind == "cloud":
        return cloud(2, 1, "#5a6474") + cloud(0, 5, "#c8d0dc")
    if kind == "fog":
        return [{"op": "line", "x1": x0, "y1": y, "x2": x0 + 10, "y2": y, "color": "#9aa4b0"}
                for x0, y in ((1, 4), (3, 7), (0, 10), (2, 13))]
    ops = cloud(1, 1, "#7a8494" if kind == "storm" else "#b8c0cc")
    if kind == "rain":
        ops += [{"op": "line", "x1": x, "y1": 11, "x2": x - 1, "y2": 14, "color": "#3c8cff"} for x in (4, 8, 12)]
    elif kind == "snow":
        ops += [{"op": "pixel", "x": x, "y": y, "color": "white"}
                for x, y in ((3, 11), (7, 12), (11, 11), (5, 14), (9, 14), (13, 14))]
    else:  # storm
        ops.append({"op": "polygon", "points": [[9, 8], [5, 12], [7, 12], [5, 15], [10, 11], [8, 11], [10, 8]],
                    "fill": "#ffd23c"})
    return ops


def build_ops(wx: Dict[str, Any], units: str, size: Tuple[int, int]) -> List[Dict[str, Any]]:
    w, h = size
    kind, label = condition(wx["code"])
    color = temp_color(wx["temp"], units)
    ops: List[Dict[str, Any]] = [{"op": "clear"}] + picture(kind, wx["day"])
    ops += [
        {"op": "text", "x": 17, "y": 1, "text": f"{round(wx['temp'])}{units.upper()}", "color": color},
        {"op": "text", "x": 17, "y": 10, "text": label, "font": "3x5", "color": "#9aa4b0"},
    ]
    # Right: 12-hour temperature sparkline above rain-chance bars.
    gx, gw = 45, w - 45
    if gw >= 8 and len(wx["temps"]) >= 2:
        temps = wx["temps"]
        ops.append({"op": "sparkline", "values": temps, "x": gx, "y": 0, "w": gw, "h": h - 6,
                    "color": temp_color(max(temps), units)})
        n = len(wx["rain"])
        ops.append({"op": "rect", "x": gx, "y": h - 1, "w": gw, "h": 1, "fill": "#0a1a30"})
        for i, p in enumerate(wx["rain"]):
            bar = round(p / 100 * 5)
            if bar:
                x0 = gx + i * gw // n
                ops.append({"op": "rect", "x": x0, "y": h - bar, "w": max(1, gx + (i + 1) * gw // n - x0 - 1),
                            "h": bar, "fill": "#3c8cff"})
    return ops


def main() -> int:
    parser = argparse.ArgumentParser(description="Show the weather on markee (data from Open-Meteo)")
    parser.add_argument("--city", help='Place name to look up, e.g. "San Francisco"')
    parser.add_argument("--lat", type=float, help="Latitude (use with --lon instead of --city)")
    parser.add_argument("--lon", type=float, help="Longitude")
    parser.add_argument("--units", choices=("c", "f"), default="c", help="Celsius or Fahrenheit (default: c)")
    parser.add_argument("--interval", type=float, default=600.0, help="Refresh seconds (default: 600)")
    parser.add_argument("--once", action="store_true", help="Show the weather once and exit")
    parser.add_argument("--url", default=default_url(), help="markee base URL")
    parser.add_argument("--token", default=os.environ.get("MARKEE_TOKEN"), help="Optional markee Bearer token")
    args = parser.parse_args()
    if not args.city and (args.lat is None or args.lon is None):
        parser.error("give --city, or both --lat and --lon")

    client = MarkeeClient(args.url, args.token)
    try:
        size = client.display_size()
    except (urllib.error.URLError, OSError, ValueError) as exc:
        print(f"Error: cannot reach markee at {args.url} ({exc})", file=sys.stderr)
        return 1

    try:
        if args.city:
            lat, lon, place = geocode(args.city)
        else:
            lat, lon, place = args.lat, args.lon, f"{args.lat:.2f},{args.lon:.2f}"
    except (urllib.error.URLError, OSError, ValueError, KeyError) as exc:
        print(f"Error: cannot look up {args.city!r} ({exc})", file=sys.stderr)
        return 1

    last: Optional[List[Dict[str, Any]]] = None
    try:
        while True:
            try:
                wx = fetch(lat, lon, args.units)
                ops = build_ops(wx, args.units, size)
                if ops != last:
                    client.draw(ops, transition="fade" if last else None)
                    last = ops
                print(f"{place}: {wx['temp']:.1f}{args.units.upper()} {condition(wx['code'])[1].lower()}")
            except (urllib.error.URLError, OSError, ValueError, KeyError) as exc:
                print(f"update failed: {exc}", file=sys.stderr)
                if args.once:
                    return 1
            if args.once:
                return 0
            time.sleep(max(60.0, args.interval))
    except KeyboardInterrupt:
        print("\nStopped.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
