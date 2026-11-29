#!/usr/bin/env python3
"""
Claude Code hook for markee: see at a glance when Claude needs you.

Wire this script to Claude Code's hooks and the display shows:
  - WORKING (amber) when you send a prompt
  - NEEDS YOU (orange, with a chime) when Claude waits for permission or input
  - DONE and how long the turn took (green, with a ding) when Claude finishes
The top line shows the project folder, so you can tell sessions apart.

The hook never blocks or breaks Claude Code: it gives markee 2 seconds,
ignores every error, and always exits 0.

Setup: add this to ~/.claude/settings.json (or a project's
.claude/settings.json), with the real path to this file:

  {
    "hooks": {
      "UserPromptSubmit": [{"hooks": [{"type": "command", "command": "python3 /path/to/markee/examples/claude_hook.py"}]}],
      "Notification":     [{"hooks": [{"type": "command", "command": "python3 /path/to/markee/examples/claude_hook.py"}]}],
      "Stop":             [{"hooks": [{"type": "command", "command": "python3 /path/to/markee/examples/claude_hook.py"}]}]
    }
  }

Try it without Claude Code:
  echo '{"hook_event_name":"Notification","cwd":"/src/myapp","session_id":"t"}' | python3 examples/claude_hook.py
"""

import argparse
import json
import os
import re
import sys
import tempfile
import time
import urllib.request
from typing import Any, Dict, List, Optional, Tuple

TIMEOUT = 2.0


def default_url() -> str:
    if os.environ.get("MARKEE_URL"):
        return os.environ["MARKEE_URL"].rstrip("/")
    host = os.environ.get("MARKEE_HOST", "127.0.0.1")
    port = os.environ.get("MARKEE_PORT", "8080")
    return f"http://{host}:{port}"


def request(base_url: str, token: Optional[str], path: str, payload: Any = None) -> Any:
    """GET path, or POST payload as JSON; returns the parsed reply."""
    headers = {"Authorization": f"Bearer {token}"} if token else {}
    data = None
    if payload is not None:
        headers["Content-Type"] = "application/json"
        data = json.dumps(payload).encode("utf-8")
    req = urllib.request.Request(f"{base_url}{path}", data=data, headers=headers,
                                 method="POST" if data is not None else "GET")
    with urllib.request.urlopen(req, timeout=TIMEOUT) as resp:
        return json.loads(resp.read().decode("utf-8") or "null")


def start_file(session_id: str) -> str:
    safe = re.sub(r"[^A-Za-z0-9_-]", "", session_id)[:64] or "default"
    return os.path.join(tempfile.gettempdir(), f"markee-claude-{safe}")


def elapsed_text(seconds: float) -> str:
    s = int(seconds)
    if s < 60:
        return f"{s}S"
    if s < 3600:
        return f"{s // 60}M{s % 60:02d}S"
    return f"{s // 3600}H{s % 3600 // 60:02d}M"


def center_band(ops: List[Dict[str, Any]], h: int) -> List[Dict[str, Any]]:
    """Move a layout made for a 16-row display to the vertical middle of a taller one."""
    top = max(0, (h - 16) // 2)
    for op in ops:
        if "y" in op:
            op["y"] += top
        if "clip" in op:
            op["clip"][1] += top
    return ops


def screen(project: str, icon: str, color: str, text: str, size: Tuple[int, int]) -> List[Dict[str, Any]]:
    w, h = size
    return center_band([
        {"op": "clear"},
        {"op": "icon", "name": icon, "x": 2, "y": 4, "color": color},
        {"op": "text", "x": 12, "y": 1, "text": project.upper(), "font": "3x5", "color": "#8899aa",
         "clip": [12, 1, w - 13, 5]},
        {"op": "text", "x": 12, "y": 8, "text": text, "color": color, "clip": [12, 8, w - 12, 8]},
    ], h)


def handle(event: Dict[str, Any], base_url: str, token: Optional[str], mute: bool) -> None:
    name = event.get("hook_event_name", "")
    project = os.path.basename(str(event.get("cwd") or "").rstrip("/")) or "CLAUDE"
    marker = start_file(str(event.get("session_id") or ""))
    sound = None
    info = request(base_url, token, "/info")
    size = (int(info["width"]), int(info["height"]))

    if name == "UserPromptSubmit":
        with open(marker, "w", encoding="utf-8") as f:
            f.write(str(time.time()))
        ops = screen(project, "bolt", "#ffb000", "WORKING", size)
    elif name == "Notification":
        ops = screen(project, "bell", "#ff8833", "NEEDS YOU", size)
        sound = "chime"
    elif name == "Stop":
        took = ""
        try:
            with open(marker, encoding="utf-8") as f:
                took = " " + elapsed_text(time.time() - float(f.read()))
        except (OSError, ValueError):
            pass  # no start marker (or an unreadable one): show DONE without the elapsed time
        ops = screen(project, "check", "#22ee88", "DONE" + took, size)
        sound = "ding"
    else:
        return

    request(base_url, token, "/draw", ops)
    if sound and not mute:
        request(base_url, token, f"/alert/{sound}", {})


def main() -> int:
    parser = argparse.ArgumentParser(description="Claude Code hook that shows Claude's state on markee")
    parser.add_argument("--url", default=default_url(), help="markee base URL")
    parser.add_argument("--token", default=os.environ.get("MARKEE_TOKEN"), help="Optional markee Bearer token")
    parser.add_argument("--mute", action="store_true", help="No sounds")
    args = parser.parse_args()
    try:
        handle(json.load(sys.stdin), args.url, args.token, args.mute)
    except Exception:  # noqa: BLE001 - a display problem must never disturb Claude Code
        pass
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
