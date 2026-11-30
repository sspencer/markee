#!/usr/bin/env python3
"""
Log file watcher for markee: flash the display when a line matches.

Follows a log file like `tail -F` (it keeps going when the file is rotated
or truncated). When a new line matches one of the patterns, the display
flashes the line as a scrolling notification and plays a bell. The rest of
the time it shows the file name, how many lines matched, and when the last
match was.

Patterns are Python regular expressions; add (?i) to ignore case. The default
matches error, fatal, exception, and traceback in any case.

Zero external Python dependencies (stdlib only).

Usage:
  python3 examples/log_watch.py /var/log/system.log
  python3 examples/log_watch.py app.log --match "deploy (finished|failed)" --match " 5[0-9][0-9] "
  python3 examples/log_watch.py build.log --from-start --cooldown 30
"""

import argparse
import json
import os
import re
import sys
import time
import urllib.error
import urllib.request
from typing import Any, Dict, Iterator, List, Optional, Tuple

DEFAULT_PATTERN = r"(?i)\b(error|fatal|exception|traceback)\b"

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

    def notify(self, text: str, color: str, sound: Optional[str]) -> None:
        body: Dict[str, Any] = {"text": text, "color": color, "border": color, "ttl": 6.0,
                                "scroll": True, "speed": 30}
        if sound:
            body["sound"] = sound
        self.request("/notify", body)


def follow(path: str, from_start: bool, poll: float = 0.5) -> Iterator[Optional[str]]:
    """Yield new complete lines of path, or None when there is nothing new (so callers can do other work)."""
    f = None
    inode = None
    pos = 0  # offset just past the last complete line
    first = True
    try:
        while True:
            try:
                st = os.stat(path)
            except FileNotFoundError:
                st = None  # rotated away; wait for the new file
            if st is not None and (f is None or st.st_ino != inode or st.st_size < pos):
                if f:
                    f.close()
                f = open(path, "rb")
                inode = st.st_ino
                if first and not from_start:
                    f.seek(0, os.SEEK_END)
                pos = f.tell()
                first = False  # after a rotation or truncation, read the new file from its start
            line = f.readline() if f else b""
            if line.endswith(b"\n"):
                pos = f.tell()
                yield line.decode("utf-8", errors="replace").rstrip("\r\n")
            else:
                if line and f:
                    f.seek(pos)  # partial line: wait for the rest
                yield None
                time.sleep(poll)
    finally:
        if f:
            f.close()


def clean(line: str) -> str:
    """Printable ASCII only, at most 200 characters (notify text is capped at 255 bytes)."""
    text = "".join(ch if 32 <= ord(ch) < 127 else " " for ch in line)
    return " ".join(text.split())[:200] or "(empty line)"


def center_band(ops: List[Dict[str, Any]], h: int) -> List[Dict[str, Any]]:
    """Move a layout made for a 16-row display to the vertical middle of a taller one."""
    top = max(0, (h - 16) // 2)
    for op in ops:
        if "y" in op:
            op["y"] += top
        if "clip" in op:
            op["clip"][1] += top
    return ops


def build_ops(name: str, count: int, last: Optional[str], size: Tuple[int, int]) -> List[Dict[str, Any]]:
    w, h = size
    color = "#ff4433" if count else "#22ee88"
    status = f"{count} {'MATCH' if count == 1 else 'MATCHES'}" + (f" {last}" if last else "")
    return center_band([
        {"op": "clear"},
        {"op": "icon", "name": "bell" if count else "check", "x": 2, "y": 4, "color": color},
        {"op": "text", "x": 12, "y": 2, "text": name.upper(), "font": "3x5", "color": "#8899aa",
         "clip": [12, 2, w - 13, 5]},
        {"op": "text", "x": 12, "y": 9, "text": status, "font": "3x5", "color": color, "clip": [12, 9, w - 13, 5]},
    ], h)


def main() -> int:
    parser = argparse.ArgumentParser(description="Flash markee when a log file line matches a pattern")
    parser.add_argument("path", help="Log file to follow")
    parser.add_argument("--match", action="append", help=f"Regex to watch for; repeat for more (default: {DEFAULT_PATTERN})")
    parser.add_argument("--from-start", action="store_true", help="Also scan the lines already in the file")
    parser.add_argument("--cooldown", type=float, default=10.0, help="Minimum seconds between sounds (default: 10)")
    parser.add_argument("--mute", action="store_true", help="No sounds")
    parser.add_argument("--url", default=default_url(), help="markee base URL")
    parser.add_argument("--token", default=os.environ.get("MARKEE_TOKEN"), help="Optional markee Bearer token")
    args = parser.parse_args()

    try:
        patterns = [re.compile(p) for p in (args.match or [DEFAULT_PATTERN])]
    except re.error as exc:
        parser.error(f"bad --match pattern: {exc}")
    if not os.path.exists(args.path):
        print(f"Error: {args.path} does not exist", file=sys.stderr)
        return 1

    client = MarkeeClient(args.url, args.token)
    try:
        size = client.display_size()
    except (urllib.error.URLError, OSError, ValueError) as exc:
        print(f"Error: cannot reach markee at {args.url} ({exc})", file=sys.stderr)
        return 1

    name = os.path.basename(args.path)
    count, last_at, last_sound = 0, None, 0.0
    pending: Optional[str] = None  # newest match not yet shown (batches bursts from --from-start)
    try:
        client.draw(build_ops(name, count, last_at, size))
        for line in follow(args.path, args.from_start):
            if line is not None:
                if any(p.search(line) for p in patterns):
                    count += 1
                    last_at = time.strftime("%H:%M")
                    pending = line
                    print(f"{last_at} {line}")
                continue
            if pending is None:
                continue
            # Caught up with the file: update the counter, then flash the newest match.
            try:
                client.draw(build_ops(name, count, last_at, size))
                now = time.monotonic()
                sound = None if args.mute or now - last_sound < args.cooldown else "bell"
                if sound:
                    last_sound = now
                client.notify(clean(pending), "#ff4433", sound)
            except (urllib.error.URLError, OSError) as exc:
                print(f"markee request failed: {exc}", file=sys.stderr)
            pending = None
    except KeyboardInterrupt:
        print("\nStopped.")
    except (urllib.error.URLError, OSError) as exc:
        print(f"Error: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
