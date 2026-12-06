#!/usr/bin/env python3
"""Scripting markee from Python 3 (stdlib only, zero third-party packages).

Usage:
  python3 examples/clients/python_demo.py
  MARKEE_URL=http://127.0.0.1:7433 MARKEE_TOKEN=secret python3 examples/clients/python_demo.py
"""

import json
import os
import sys
import time
import urllib.error
import urllib.request

BASE_URL = os.environ.get("MARKEE_URL", "http://127.0.0.1:7433").rstrip("/")
TOKEN = os.environ.get("MARKEE_TOKEN", "")


def api(method: str, path: str, body=None, timeout: float = 10.0):
    headers = {}
    data = None
    if TOKEN:
        headers["Authorization"] = f"Bearer {TOKEN}"
    if body is not None:
        headers["Content-Type"] = "application/json"
        data = json.dumps(body).encode("utf-8")
    req = urllib.request.Request(f"{BASE_URL}{path}", data=data, headers=headers, method=method)
    with urllib.request.urlopen(req, timeout=timeout) as resp:
        raw = resp.read().decode("utf-8")
        return json.loads(raw) if raw else None


def main() -> int:
    info = api("GET", "/info")
    w = int(info.get("width", 72))
    print(f"Connected to markee ({w}x{info.get('height', 16)}) at {BASE_URL}")

    # 1. Draw a scene with icon, text, and a sparkline.
    api("POST", "/draw?transition=fade", [
        {"op": "clear"},
        {"op": "icon", "name": "star", "x": 2, "y": 4, "color": "#ffd23c"},
        {"op": "text", "x": 12, "y": 1, "text": "PYTHON", "font": "3x5", "color": "#3776ab"},
        {"op": "text", "x": 12, "y": 9, "text": "READY", "font": "3x5", "color": "#c8d0dc"},
        {
            "op": "sparkline",
            "x": max(40, w - 28),
            "y": 2,
            "w": 26,
            "h": 12,
            "values": [3, 6, 4, 9, 7, 11, 8, 12],
            "color": "#ffd23c",
        },
    ])
    time.sleep(2.0)

    # 2. Show a 3-second transient notification (previous scene auto-restores).
    api("POST", "/notify", {
        "text": "HELLO PYTHON!",
        "color": "#38e8b0",
        "ttl": 3,
        "sound": "chime",
    })
    time.sleep(3.2)

    # 3. Interactive click counter via long-polling /events.
    since = int(api("GET", "/events?since=0").get("last_id", 0))
    clicks = 0

    def draw_counter():
        api("POST", "/draw", [
            {"op": "clear"},
            {"op": "text", "y": 1, "text": "CLICK MARKEE", "font": "3x5", "color": "#9aa4b0"},
            {"op": "text", "y": 8, "text": f"CLICKS: {clicks}", "font": "6x8", "color": "#ffd23c"},
        ])

    draw_counter()
    print("Click the markee display (Ctrl-C to exit)...")
    try:
        while True:
            ev = api("GET", f"/events?since={since}&wait=5000")
            since = int(ev.get("last_id", since))
            for item in ev.get("events", []):
                if item.get("type") in ("click", "button"):
                    clicks += 1
                    draw_counter()
    except KeyboardInterrupt:
        print("\nStopped.")
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (urllib.error.URLError, OSError) as exc:
        print(f"Error: {exc}", file=sys.stderr)
        raise SystemExit(1)
