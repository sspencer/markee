#!/usr/bin/env python3
"""
Uptime monitor for markee: is everything up?

Checks a list of websites and services in parallel every 30 seconds:
  - URLs (http:// or https://) are up when they answer with a status below 400
  - host:port targets are up when a TCP connection opens (databases, SSH, ...)

The display shows how many are up, the names of the ones that are down (or
the average response time when all are up), and a strip with one green or
red segment per target. When a target goes down or comes back, it flashes a
notification and plays a sound.

Name a target with NAME=target; otherwise its host name is used.

Zero external Python dependencies (stdlib only).

Usage:
  python3 examples/uptime.py https://example.com https://github.com
  python3 examples/uptime.py SITE=https://example.com DB=db.internal:5432 SSH=10.0.0.5:22
  python3 examples/uptime.py --interval 60 --timeout 3 https://example.com
"""

import argparse
import json
import os
import re
import socket
import sys
import time
import urllib.error
import urllib.parse
import urllib.request
from concurrent.futures import ThreadPoolExecutor
from typing import Any, Dict, List, Optional, Tuple

def default_url() -> str:
    if os.environ.get("MARKEE_URL"):
        return os.environ["MARKEE_URL"].rstrip("/")
    host = os.environ.get("MARKEE_HOST", "127.0.0.1")
    port = os.environ.get("MARKEE_PORT", "8080")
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

    def notify(self, text: str, color: str, sound: Optional[str]) -> None:
        body: Dict[str, Any] = {"text": text, "color": color, "border": color, "ttl": 4.0}
        if sound:
            body["sound"] = sound
        self.request("/notify", body)


def parse_target(spec: str) -> Tuple[str, str]:
    m = re.match(r"^([A-Za-z0-9_.-]+)=(.+)$", spec)
    if m:
        return m.group(1).upper(), m.group(2)
    host = (urllib.parse.urlsplit(spec).hostname or spec) if "://" in spec else spec.rsplit(":", 1)[0]
    if host.startswith("www."):
        host = host[4:]
    is_ip = host.replace(".", "").isdigit() or ":" in host
    return (host if is_ip else host.split(".")[0]).upper(), spec  # "github.com" -> "GITHUB"


def check(target: str, timeout: float) -> Tuple[bool, float, str]:
    """(up, milliseconds, detail)."""
    t0 = time.monotonic()
    try:
        if "://" in target:
            req = urllib.request.Request(target, headers={"User-Agent": "markee-uptime-example"})
            with urllib.request.urlopen(req, timeout=timeout) as resp:
                status = resp.status
            return status < 400, (time.monotonic() - t0) * 1000, f"HTTP {status}"
        host, _, port = target.rpartition(":")
        if not host or not port.isdigit():
            return False, 0.0, "expected host:port"
        with socket.create_connection((host.strip("[]"), int(port)), timeout=timeout):
            pass
        return True, (time.monotonic() - t0) * 1000, "open"
    except urllib.error.HTTPError as exc:
        return False, (time.monotonic() - t0) * 1000, f"HTTP {exc.code}"
    except (urllib.error.URLError, OSError, ValueError) as exc:
        reason = getattr(exc, "reason", exc)
        return False, (time.monotonic() - t0) * 1000, str(reason)


def build_ops(names: List[str], results: List[Tuple[bool, float, str]], size: Tuple[int, int]) -> List[Dict[str, Any]]:
    w, h = size
    up = [r[0] for r in results]
    down = [n for n, ok in zip(names, up) if not ok]
    ok = not down
    color = "#22ee88" if ok else "#ff4433"
    if ok:
        avg = sum(r[1] for r in results) / len(results)
        detail = f"AVG {avg:.0f}MS"
    else:
        detail = " ".join(down)
    ops: List[Dict[str, Any]] = [
        {"op": "clear", "color": "#04100a" if ok else "#1a0404"},
        {"op": "icon", "name": "check" if ok else "cross", "x": 2, "y": 0, "color": color},
        {"op": "text", "x": 12, "y": 0, "text": f"{sum(up)}/{len(up)} UP" if ok else f"{len(down)} DOWN",
         "color": color},
        {"op": "text", "x": 12, "y": 9, "text": detail, "font": "3x5",
         "color": "#9aa4b0" if ok else "#ff8877", "clip": [12, 9, w - 13, 5]},
    ]
    # One segment per target along the bottom.
    n = len(up)
    for i, is_up in enumerate(up):
        x0 = 2 + i * (w - 4) // n
        x1 = 2 + (i + 1) * (w - 4) // n
        ops.append({"op": "rect", "x": x0, "y": h - 2, "w": max(1, x1 - x0 - (1 if (w - 4) // n >= 3 else 0)),
                    "h": 2, "fill": "#22ee88" if is_up else "#ff4433"})
    return ops


def main() -> int:
    parser = argparse.ArgumentParser(description="Show whether websites and services are up on markee")
    parser.add_argument("targets", nargs="+", help="URL, host:port, or NAME=URL / NAME=host:port")
    parser.add_argument("--interval", type=float, default=30.0, help="Seconds between checks (default: 30)")
    parser.add_argument("--timeout", type=float, default=5.0, help="Seconds before a check fails (default: 5)")
    parser.add_argument("--mute", action="store_true", help="No sounds on changes")
    parser.add_argument("--once", action="store_true", help="Check once and exit (exit 1 if anything is down)")
    parser.add_argument("--url", default=default_url(), help="markee base URL")
    parser.add_argument("--token", default=os.environ.get("MARKEE_TOKEN"), help="Optional markee Bearer token")
    args = parser.parse_args()

    named = [parse_target(t) for t in args.targets]
    names = [n for n, _ in named]
    client = MarkeeClient(args.url, args.token)
    try:
        size = client.display_size()
    except (urllib.error.URLError, OSError, ValueError) as exc:
        print(f"Error: cannot reach markee at {args.url} ({exc})", file=sys.stderr)
        return 1

    last_up: Optional[List[bool]] = None
    last_ops: Optional[List[Dict[str, Any]]] = None
    pool = ThreadPoolExecutor(max_workers=min(16, len(named)))
    try:
        while True:
            results = list(pool.map(lambda t: check(t[1], args.timeout), named))
            up = [r[0] for r in results]
            for name, (ok, ms, detail) in zip(names, results):
                print(f"{name:12} {'up  ' if ok else 'DOWN'} {ms:6.0f} ms  {detail}")
            print()
            try:
                ops = build_ops(names, results, size)
                if ops != last_ops:
                    client.draw(ops)
                    last_ops = ops
                if last_up is not None:
                    went_down = [n for n, a, b in zip(names, last_up, up) if a and not b]
                    came_up = [n for n, a, b in zip(names, last_up, up) if b and not a]
                    if went_down:
                        client.notify(" ".join(went_down) + " DOWN", "#ff4433", None if args.mute else "bell")
                    elif came_up:
                        client.notify(" ".join(came_up) + " UP", "#22ee88", None if args.mute else "chime")
            except (urllib.error.URLError, OSError) as exc:
                print(f"markee request failed: {exc}", file=sys.stderr)
            last_up = up
            if args.once:
                return 0 if all(up) else 1
            time.sleep(max(1.0, args.interval))
    except KeyboardInterrupt:
        print("\nStopped.")
    finally:
        pool.shutdown(wait=False)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
