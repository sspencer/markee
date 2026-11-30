#!/usr/bin/env python3
"""
Run any command and show its progress and result on markee.

While the command runs, the display shows a spinner, the command, and the
elapsed time. When it ends, it shows a green check or a red cross with the
total time and plays a chime (success) or a bell (failure). The command's
output still goes to your terminal, and run.py exits with the command's
exit code, so it drops into scripts and Makefiles unchanged.

If markee is not running, the command still runs; only the display is skipped.

Zero external Python dependencies (stdlib only).

Usage:
  python3 examples/run.py -- make test
  python3 examples/run.py --label DEPLOY -- ./deploy.sh production
  python3 examples/run.py --mute -- cargo build --release
"""

import argparse
import json
import math
import os
import subprocess
import sys
import time
import urllib.error
import urllib.request
from typing import Any, Dict, List, Optional, Tuple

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


def clock(seconds: float) -> str:
    s = int(seconds)
    return f"{s // 3600}:{s % 3600 // 60:02d}:{s % 60:02d}" if s >= 3600 else f"{s // 60}:{s % 60:02d}"


def spinner(phase: int) -> List[Dict[str, Any]]:
    """A dot circling the left box, with a fading tail."""
    ops = []
    for tail, color in ((2, "#402c00"), (1, "#a07000"), (0, "#ffb000")):
        a = (phase - tail) * math.pi / 4
        x, y = 5 + round(3 * math.cos(a)), 7 + round(3 * math.sin(a))
        ops.append({"op": "rect", "x": x - 1, "y": y - 1, "w": 2, "h": 2, "fill": color})
    return ops


def label_op(label: str, w: int) -> Dict[str, Any]:
    return {"op": "text", "x": 12, "y": 1, "text": label.upper(), "font": "3x5", "color": "#c8d0dc",
            "clip": [12, 1, w - 13, 5]}


def running_ops(label: str, elapsed: float, phase: int, w: int) -> List[Dict[str, Any]]:
    return [{"op": "clear"}] + spinner(phase) + [
        label_op(label, w),
        {"op": "text", "x": 12, "y": 8, "text": clock(elapsed), "color": "#ffb000"},
    ]


def done_ops(label: str, elapsed: float, ok: bool, w: int) -> List[Dict[str, Any]]:
    color = "#22ee88" if ok else "#ff4433"
    return [
        {"op": "clear", "color": "#04160c" if ok else "#1a0404"},
        {"op": "icon", "name": "check" if ok else "cross", "x": 2, "y": 4, "color": color},
        label_op(label, w),
        {"op": "text", "x": 12, "y": 8, "text": ("OK " if ok else "FAIL ") + clock(elapsed), "color": color},
    ]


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
    parser = argparse.ArgumentParser(description="Run a command and show its status on markee",
                                     usage="%(prog)s [options] -- command [args...]")
    parser.add_argument("--label", help="Text for the top line (default: the command)")
    parser.add_argument("--mute", action="store_true", help="No sound when the command ends")
    parser.add_argument("--url", default=default_url(), help="markee base URL")
    parser.add_argument("--token", default=os.environ.get("MARKEE_TOKEN"), help="Optional markee Bearer token")
    parser.add_argument("command", nargs=argparse.REMAINDER, help="Command to run, after --")
    args = parser.parse_args()
    command = args.command[1:] if args.command[:1] == ["--"] else args.command
    if not command:
        parser.error("give a command to run, e.g. run.py -- make test")
    label = args.label or " ".join(command)

    client: Optional[MarkeeClient] = MarkeeClient(args.url, args.token)
    w, h = 72, 16
    try:
        w, h = client.display_size()
    except (urllib.error.URLError, OSError, ValueError) as exc:
        print(f"run.py: markee not reachable at {args.url} ({exc}); running without the display",
              file=sys.stderr)
        client = None

    def show(ops: List[Dict[str, Any]], transition: Optional[str] = None) -> None:
        nonlocal client
        if client:
            try:
                client.draw(center_band(ops, h), transition)
            except (urllib.error.URLError, OSError) as exc:
                print(f"run.py: markee request failed ({exc}); continuing without the display",
                      file=sys.stderr)
                client = None

    start = time.monotonic()
    try:
        proc = subprocess.Popen(command)
    except OSError as exc:
        print(f"run.py: cannot run {command[0]!r}: {exc}", file=sys.stderr)
        show(done_ops(label, 0, False, w))
        return 127

    phase = 0
    while True:
        try:
            code = proc.wait(timeout=0.25)
            break
        except subprocess.TimeoutExpired:
            show(running_ops(label, time.monotonic() - start, phase, w))
            phase += 1
        except KeyboardInterrupt:
            # The terminal sent Ctrl-C to the command too; wait for it to stop.
            continue

    elapsed = time.monotonic() - start
    ok = code == 0
    show(done_ops(label, elapsed, ok, w), transition="fade")
    if client and not args.mute:
        try:
            client.request(f"/alert/{'chime' if ok else 'bell'}", {})
        except (urllib.error.URLError, OSError):
            pass  # the sound is optional; the command's result is already on screen
    return code if code >= 0 else 128 - code  # killed by signal N -> 128+N, like a shell


if __name__ == "__main__":
    raise SystemExit(main())
