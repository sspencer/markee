#!/usr/bin/env python3
"""
Google Antigravity hook for markee: see at a glance what the agent is doing.

Wire this script to Antigravity's lifecycle hooks and the display shows:
  - READY (blue) when a new session starts
  - WORKING (amber) while the agent is thinking and running tools
  - NEEDS YOU (orange, with a chime) when Antigravity calls ask_question
  - DONE and how long the turn took (green, with a ding), CANCELED (slate),
    or ERROR (red, with a bell) when the turn ends
The top line shows the project folder, so you can tell sessions apart.

The hook never blocks or breaks Antigravity: it gives markee 2 seconds,
ignores every error, always writes a valid JSON hook response to stdout,
and always exits 0.

Setup: add this to ~/.gemini/config/hooks.json (global) or
.agents/hooks.json (project-specific), with the real path to this file:

  {
    "markee": {
      "SessionStart": [
        {"type": "command", "command": "python3 /path/to/markee/examples/antigravity_hook.py"}
      ],
      "PreInvocation": [
        {"type": "command", "command": "python3 /path/to/markee/examples/antigravity_hook.py"}
      ],
      "PreToolUse": [
        {
          "matcher": "ask_question",
          "hooks": [
            {"type": "command", "command": "python3 /path/to/markee/examples/antigravity_hook.py"}
          ]
        }
      ],
      "Stop": [
        {"type": "command", "command": "python3 /path/to/markee/examples/antigravity_hook.py"}
      ]
    }
  }

Try it without Antigravity:
  echo '{"hookEventName":"PreInvocation","cwd":"/src/myapp","conversationId":"t"}' | python3 examples/antigravity_hook.py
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


def start_file(conversation_id: str) -> str:
    safe = re.sub(r"[^A-Za-z0-9_-]", "", conversation_id)[:64] or "default"
    return os.path.join(tempfile.gettempdir(), f"markee-antigravity-{safe}")


def elapsed_text(seconds: float) -> str:
    s = max(0, int(seconds))
    if s < 60:
        return f"{s}S"
    if s < 3600:
        return f"{s // 60}M{s % 60:02d}S"
    return f"{s // 3600}H{s % 3600 // 60:02d}M"


def project_name(event: Dict[str, Any]) -> str:
    path = event.get("cwd") or ""
    if not path:
        workspaces = event.get("workspacePaths")
        if isinstance(workspaces, list) and workspaces:
            path = workspaces[0] or ""
    return os.path.basename(str(path).rstrip("/\\")) or "ANTIGRAVITY"


def tool_name(event: Dict[str, Any]) -> str:
    call = event.get("toolCall")
    if isinstance(call, dict):
        return str(call.get("name") or "")
    return ""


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


def hook_response(event: Dict[str, Any]) -> Dict[str, Any]:
    """Return the required Antigravity hook JSON response without altering permissions."""
    name = event.get("hookEventName", "")
    if name == "Stop":
        return {"decision": "allow"}
    if name == "PreToolUse":
        # Never auto-approve arbitrary tools; ask_question itself only prompts the user.
        return {"decision": "allow" if tool_name(event) == "ask_question" else "ask"}
    return {}


def handle(event: Dict[str, Any], base_url: str, token: Optional[str], mute: bool) -> None:
    name = event.get("hookEventName", "")
    project = project_name(event)
    marker = start_file(str(event.get("conversationId") or ""))
    sound: Optional[str] = None

    if name == "SessionStart":
        try:
            os.unlink(marker)
        except OSError:
            pass
        icon, color, text = "star", "#44aaff", "READY"
    elif name == "PreInvocation":
        # Keep the first timestamp so multi-tool turns measure the whole turn.
        try:
            with open(marker, "x", encoding="utf-8") as f:
                f.write(str(time.time()))
        except FileExistsError:
            pass
        icon, color, text = "bolt", "#ffb000", "WORKING"
    elif name == "PreToolUse":
        if tool_name(event) != "ask_question":
            return
        icon, color, text, sound = "bell", "#ff8833", "NEEDS YOU", "chime"
    elif name == "Stop":
        took = ""
        try:
            with open(marker, encoding="utf-8") as f:
                took = " " + elapsed_text(time.time() - float(f.read()))
        except (OSError, ValueError):
            pass  # no start marker (or an unreadable one): show DONE without the elapsed time
        try:
            os.unlink(marker)
        except OSError:
            pass
        reason = str(event.get("terminationReason") or "")
        if reason == "ERROR" or event.get("error"):
            icon, color, text, sound = "cross", "#ff4455", "ERROR", "bell"
        elif reason == "USER_CANCELED":
            icon, color, text = "pause", "#8899aa", "CANCELED"
        else:
            icon, color, text, sound = "check", "#22ee88", "DONE" + took, "ding"
    else:
        return

    info = request(base_url, token, "/info")
    size = (int(info["width"]), int(info["height"]))
    request(base_url, token, "/draw", screen(project, icon, color, text, size))
    if sound and not mute:
        request(base_url, token, f"/alert/{sound}", {})


def main() -> int:
    parser = argparse.ArgumentParser(description="Antigravity hook that shows agent state on markee")
    parser.add_argument("--url", default=default_url(), help="markee base URL")
    parser.add_argument("--token", default=os.environ.get("MARKEE_TOKEN"), help="Optional markee Bearer token")
    parser.add_argument("--mute", action="store_true", help="No sounds")
    args = parser.parse_args()
    event: Dict[str, Any] = {}
    try:
        parsed = json.load(sys.stdin)
        if isinstance(parsed, dict):
            event = parsed
            handle(event, args.url, args.token, args.mute)
    except Exception:  # noqa: BLE001 - a display problem must never disturb Antigravity
        pass
    print(json.dumps(hook_response(event)))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
