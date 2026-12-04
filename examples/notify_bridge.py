#!/usr/bin/env python3
"""
Desktop notification bridge for markee (Linux).

Mirrors the desktop notifications other apps send (notify-send, your browser,
chat apps, build tools, ...) onto the markee display as transient /notify
banners. Your normal notification daemon (mako, dunst, swaync, GNOME, KDE,
Quickshell, ...) keeps showing them as usual: the bridge only listens.

It watches the session bus with `busctl --user monitor` (part of systemd),
so it needs no Python packages and no D-Bus bindings.

Features:
  - Urgency-aware styling: critical notifications get a red border and a chime
  - Long text scrolls; markup (<b>, <a href>, &amp;) is stripped
  - Filters: --ignore / --only by app name, --min-urgency
  - Skips on-screen-display popups (volume/brightness "synchronous" hints)
  - Reconnects if the notification service restarts

Usage:
  python3 examples/notify_bridge.py
  python3 examples/notify_bridge.py --ignore Spotify --min-urgency normal
  python3 examples/notify_bridge.py --dry-run          # print what would be shown

Run it at login as a systemd user service (see docs/examples.md).
"""

import argparse
import html
import json
import os
import re
import shutil
import subprocess
import sys
import time
import unicodedata
import urllib.error
import urllib.request
from typing import Any, Dict, List, Optional

URGENCY_NAMES = {"low": 0, "normal": 1, "critical": 2}

# Hints that mark OSD-style popups (volume/brightness bars) rather than real notifications.
OSD_HINTS = ("x-canonical-private-synchronous", "synchronous", "x-dunst-stack-tag")

MONITOR_CMD = ["busctl", "--user", "monitor", "--json=short", "org.freedesktop.Notifications"]

# Typographic punctuation folded to ASCII before the LED fonts see it.
PUNCTUATION = str.maketrans({
    0x2018: "'", 0x2019: "'", 0x201C: '"', 0x201D: '"',
    0x2013: "-", 0x2014: "-", 0x2026: "...", 0x00A0: " ",
})


def default_url() -> str:
    if os.environ.get("MARKEE_URL"):
        return os.environ["MARKEE_URL"].rstrip("/")
    host = os.environ.get("MARKEE_HOST", "127.0.0.1")
    port = os.environ.get("MARKEE_PORT", "7433")
    return f"http://{host}:{port}"


def plain_text(s: str) -> str:
    """Strip notification markup and fold the text to what the LED fonts can draw."""
    s = re.sub(r"<[^>]+>", "", s or "")
    s = html.unescape(s).translate(PUNCTUATION)
    s = unicodedata.normalize("NFKD", s)
    s = "".join(ch for ch in s if not unicodedata.combining(ch))
    s = "".join(ch if 32 <= ord(ch) < 127 else " " for ch in s)
    return re.sub(r"\s+", " ", s).strip()


def clip_text(s: str, limit: int = 255) -> str:
    """markee's /notify text is at most 255 bytes (ASCII by now, so bytes == chars)."""
    return s if len(s) <= limit else s[: limit - 3].rstrip() + "..."


def hint_value(hints: Dict[str, Any], key: str) -> Any:
    v = hints.get(key)
    return v.get("data") if isinstance(v, dict) else v


class Markee:
    def __init__(self, url: str, token: Optional[str]) -> None:
        self.url = url.rstrip("/")
        self.token = token
        self.width = 72

    def request(self, path: str, body: Optional[Dict[str, Any]] = None) -> Any:
        data = json.dumps(body).encode() if body is not None else None
        req = urllib.request.Request(self.url + path, data=data, method="POST" if data else "GET")
        req.add_header("Content-Type", "application/json")
        if self.token:
            req.add_header("Authorization", f"Bearer {self.token}")
        with urllib.request.urlopen(req, timeout=5) as resp:
            return json.loads(resp.read() or b"null")

    def probe(self) -> None:
        try:
            info = self.request("/info")
            self.width = int(info.get("width", 72))
        except (urllib.error.URLError, OSError, ValueError):
            pass  # markee may start later; each banner is sent on its own


def build_banner(args: argparse.Namespace, app: str, summary: str, body: str, urgency: int,
                 width: int) -> Dict[str, Any]:
    fields = {"app": plain_text(app), "summary": plain_text(summary), "body": plain_text(body)}
    template = args.format if fields["body"] else args.format_no_body
    text = clip_text(template.format(**fields).strip(" :-") or fields["app"] or "Notification")
    banner: Dict[str, Any] = {"text": text, "ttl": args.ttl, "color": "warmwhite", "bg": "black"}
    if urgency >= 2:
        banner.update({"border": "red", "color": "white", "ttl": args.ttl * 2})
        if args.critical_sound != "none":
            banner["sound"] = args.critical_sound
    elif urgency == 1:
        banner["border"] = args.border
    else:
        banner["color"] = "gray"
    if args.sound != "none" and "sound" not in banner:
        banner["sound"] = args.sound
    if len(text) * 6 > width:  # wider than the panel in the default 6x8 font
        banner["scroll"] = True
        # Long enough for the text to scroll past once at the default 24 px/s.
        banner["ttl"] = max(banner["ttl"], min(30.0, 3.0 + len(text) * 6 / 24.0))
    return banner


def wanted(args: argparse.Namespace, app: str, hints: Dict[str, Any], urgency: int) -> bool:
    name = (app or "").lower()
    if args.only and name not in args.only:
        return False
    if name in args.ignore:
        return False
    if urgency < args.min_urgency:
        return False
    if not args.include_osd and any(k in hints for k in OSD_HINTS):
        return False
    if hint_value(hints, "transient") and not args.include_transient:
        return False
    return True


def handle_message(args: argparse.Namespace, markee: Markee, msg: Dict[str, Any]) -> None:
    if msg.get("type") != "method_call" or msg.get("member") != "Notify":
        return
    if msg.get("interface") != "org.freedesktop.Notifications":
        return
    data: List[Any] = (msg.get("payload") or {}).get("data") or []
    if len(data) < 7:
        return
    app, _replaces, _icon, summary, body, _actions, hints = data[:7]
    hints = hints if isinstance(hints, dict) else {}
    urgency = hint_value(hints, "urgency")
    urgency = int(urgency) if isinstance(urgency, int) else 1
    if not wanted(args, app, hints, urgency):
        return
    banner = build_banner(args, app, summary, body, urgency, markee.width)
    if args.dry_run:
        print(json.dumps(banner), flush=True)
        return
    try:
        markee.request("/notify", banner)
    except (urllib.error.URLError, OSError) as e:
        print(f"notify_bridge: markee unreachable at {markee.url}: {e}", file=sys.stderr, flush=True)


def monitor(args: argparse.Namespace, markee: Markee) -> None:
    while True:
        try:
            proc = subprocess.Popen(MONITOR_CMD, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                                    text=True, bufsize=1)
        except OSError as e:
            sys.exit(f"notify_bridge: cannot run busctl: {e}")
        assert proc.stdout is not None
        for line in proc.stdout:
            try:
                msg = json.loads(line)
            except ValueError:
                continue
            handle_message(args, markee, msg)
        proc.wait()
        print("notify_bridge: bus monitor exited; reconnecting in 2s", file=sys.stderr, flush=True)
        time.sleep(2)


def main() -> None:
    parser = argparse.ArgumentParser(description="Mirror desktop notifications onto a markee display.")
    parser.add_argument("--url", default=default_url(), help="markee base URL (default: MARKEE_URL or http://127.0.0.1:7433)")
    parser.add_argument("--token", default=os.environ.get("MARKEE_TOKEN"), help="Optional markee Bearer token")
    parser.add_argument("--ttl", type=float, default=6.0, help="Seconds to show each banner (default 6; critical x2)")
    parser.add_argument("--format", default="{summary}: {body}",
                        help="Banner text with a body; fields {app} {summary} {body} (default '{summary}: {body}')")
    parser.add_argument("--format-no-body", default="{summary}", help="Banner text without a body (default '{summary}')")
    parser.add_argument("--border", default="cyan", help="Border color for normal notifications (default cyan)")
    parser.add_argument("--sound", default="none", help="Alert sound for every banner: ding, chime, bell or none (default)")
    parser.add_argument("--critical-sound", default="chime", help="Alert sound for critical notifications (default chime; 'none' to mute)")
    parser.add_argument("--ignore", action="append", default=[], metavar="APP", help="Skip notifications from APP (repeatable)")
    parser.add_argument("--only", action="append", default=[], metavar="APP", help="Show only notifications from APP (repeatable)")
    parser.add_argument("--min-urgency", choices=URGENCY_NAMES.keys(), default="low", help="Lowest urgency to show (default low)")
    parser.add_argument("--include-osd", action="store_true", help="Also show volume/brightness OSD popups")
    parser.add_argument("--include-transient", action="store_true", help="Also show notifications marked transient")
    parser.add_argument("--dry-run", action="store_true", help="Print the banners as JSON instead of sending them")
    args = parser.parse_args()
    args.ignore = {a.lower() for a in args.ignore}
    args.only = {a.lower() for a in args.only}
    args.min_urgency = URGENCY_NAMES[args.min_urgency]

    if not shutil.which("busctl"):
        sys.exit("notify_bridge: busctl (systemd) is required to watch the session bus")
    if not os.environ.get("DBUS_SESSION_BUS_ADDRESS") and not os.environ.get("XDG_RUNTIME_DIR"):
        sys.exit("notify_bridge: no session bus (run it inside your desktop session)")

    markee = Markee(args.url, args.token)
    markee.probe()
    try:
        monitor(args, markee)
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
