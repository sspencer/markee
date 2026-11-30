#!/usr/bin/env python3
"""
Update a running markee LED display with short AI agent progress messages.

Intended to be invoked by an AI coding agent via the markee-status skill
(SKILL.md). Shows the active git branch (or folder name) on the top row and a
short status or commit summary on the bottom row, with an icon and optional
progress bar.

Never blocks or breaks the caller: uses a 2-second timeout and exits 0 even if
markee is not running (pass --strict to exit non-zero on connection errors).
"""

import argparse
import json
import os
import subprocess
import sys
import urllib.error
import urllib.request
from typing import Any, Dict, List, Optional, Tuple

TIMEOUT = 2.0

# State -> (icon, color, default_sound)
STATES: Dict[str, Tuple[str, str, Optional[str]]] = {
    "working": ("bolt", "#ffb000", None),
    "testing": ("play", "#44aaff", None),
    "commit": ("star", "#33ddff", None),
    "waiting": ("bell", "#ff8833", "chime"),
    "done": ("check", "#22ee88", "ding"),
    "error": ("cross", "#ff4455", "bell"),
}

# Approximate glyph widths (including 1-px advance) for markee's "prop" font
NARROW_CHARS = set(" !'.,:;iIl|1")
WIDE_CHARS = set("MWmw@#%&")
UPPER_OR_DIGIT = set("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789")


def default_url() -> str:
    if os.environ.get("MARKEE_URL"):
        return os.environ["MARKEE_URL"].rstrip("/")
    host = os.environ.get("MARKEE_HOST", "127.0.0.1")
    port = os.environ.get("MARKEE_PORT", "8080")
    return f"http://{host}:{port}"


def request(base_url: str, token: Optional[str], path: str, payload: Any = None) -> Any:
    """GET path, or POST JSON payload; returns decoded JSON response."""
    headers: Dict[str, str] = {}
    if token:
        headers["Authorization"] = f"Bearer {token}"
    data = None
    if payload is not None:
        headers["Content-Type"] = "application/json"
        data = json.dumps(payload).encode("utf-8")
    req = urllib.request.Request(
        f"{base_url}{path}",
        data=data,
        headers=headers,
        method="POST" if data is not None else "GET",
    )
    with urllib.request.urlopen(req, timeout=TIMEOUT) as resp:
        return json.loads(resp.read().decode("utf-8") or "null")


def detect_header() -> str:
    """Return the current git branch name, short SHA, or working directory name."""
    try:
        proc = subprocess.run(
            ["git", "rev-parse", "--abbrev-ref", "HEAD"],
            capture_output=True,
            text=True,
            timeout=1.0,
            check=False,
        )
        branch = proc.stdout.strip()
        if proc.returncode == 0 and branch:
            if branch == "HEAD":
                sha = subprocess.run(
                    ["git", "rev-parse", "--short", "HEAD"],
                    capture_output=True,
                    text=True,
                    timeout=1.0,
                    check=False,
                ).stdout.strip()
                if sha:
                    return sha
            else:
                return branch
    except (OSError, subprocess.SubprocessError):
        # Not in a git repo or git is unavailable; fall back to folder name.
        pass
    return os.path.basename(os.getcwd().rstrip("/\\")) or "AGENT"


def sanitize_3x5(text: str) -> str:
    """Map text into characters supported by markee's 3x5 bitmap font."""
    allowed = set("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789 !.:-+/")
    cleaned = text.replace("_", "-").upper()
    return "".join(ch if ch in allowed else "-" for ch in cleaned).strip()


def sanitize_ascii(text: str) -> str:
    """Collapse whitespace and replace non-ASCII characters with printable ASCII."""
    collapsed = " ".join(text.split())
    return "".join(ch if 0x20 <= ord(ch) <= 0x7E else "?" for ch in collapsed)


def estimate_prop_width(text: str) -> int:
    if not text:
        return 0
    total = 0
    for idx, ch in enumerate(text):
        if ch == " ":
            total += 3
            continue
        if ch in NARROW_CHARS:
            gw = 2
        elif ch in WIDE_CHARS or ch in UPPER_OR_DIGIT:
            gw = 5
        else:
            gw = 4
        total += gw + (1 if idx + 1 < len(text) else 0)
    return total


def wrap_two_lines(text: str, max_px: int) -> Tuple[str, str]:
    """Word-wrap text into at most two lines targeting max_px on the first line."""
    if estimate_prop_width(text) <= max_px:
        return text, ""
    words = text.split()
    if len(words) <= 1:
        return text, ""
    line1_words: List[str] = []
    for i, word in enumerate(words):
        candidate = " ".join(line1_words + [word])
        if line1_words and estimate_prop_width(candidate) > max_px:
            return " ".join(line1_words), " ".join(words[i:])
        line1_words.append(word)
    return text, ""


def center_band(ops: List[Dict[str, Any]], h: int, band_h: int) -> List[Dict[str, Any]]:
    """Center a band_h-row layout vertically on taller displays."""
    top = max(0, (h - band_h) // 2)
    for op in ops:
        if "y" in op:
            op["y"] += top
        if "clip" in op:
            op["clip"][1] += top
    return ops


def build_ops(
    header: str,
    message: str,
    detail: Optional[str],
    icon: str,
    color: str,
    progress: Optional[int],
    size: Tuple[int, int],
) -> List[Dict[str, Any]]:
    w, h = size
    clip_x = 12
    clip_w = max(8, w - clip_x - 1)
    three_line = h >= 24
    band_h = 24 if three_line else 16

    hdr = sanitize_3x5(header)
    raw_lines = [part.strip() for part in message.splitlines() if part.strip()]
    msg = sanitize_ascii(raw_lines[0] if raw_lines else message)
    extra = sanitize_ascii(detail) if detail is not None else (
        sanitize_ascii(" ".join(raw_lines[1:])) if len(raw_lines) > 1 else ""
    )

    pct = max(0, min(100, progress)) if progress is not None else None

    if three_line:
        if pct is not None:
            icon_y, hdr_y, line2_y, line3_y, bar_y = 7, 0, 6, 14, 22
        else:
            icon_y, hdr_y, line2_y, line3_y, bar_y = 8, 1, 8, 16, 22
    else:
        if pct is not None:
            icon_y, hdr_y, line2_y, line3_y, bar_y = 3, 0, 6, 0, 14
        else:
            icon_y, hdr_y, line2_y, line3_y, bar_y = 4, 1, 8, 0, 14

    # Draw static background elements first; any scrolling text op MUST be last
    # so markee preserves everything before it as the background behind the scroller.
    ops: List[Dict[str, Any]] = [
        {"op": "clear"},
        {"op": "icon", "name": icon, "x": 2, "y": icon_y, "color": color},
    ]

    if pct is not None:
        ops.append(
            {
                "op": "progress",
                "value": pct,
                "max": 100,
                "x": 0,
                "y": bar_y,
                "w": w,
                "h": 2,
                "color": color,
                "bg": "#181a20",
            }
        )

    if hdr:
        # Show the tail of long branch prefixes (e.g. feat/add-foo -> ADD-FOO)
        max_hdr_chars = max(1, clip_w // 4)
        if len(hdr) > max_hdr_chars and "/" in hdr:
            hdr = hdr.rsplit("/", 1)[-1]
        ops.append(
            {
                "op": "text",
                "x": clip_x,
                "y": hdr_y,
                "text": hdr,
                "font": "3x5",
                "color": "#8899aa",
                "clip": [clip_x, hdr_y, clip_w, 5],
            }
        )

    text_ops: List[Tuple[Dict[str, Any], bool]] = []
    if three_line:
        if extra:
            line2, line3 = msg, extra
            line3_color = "#d8e2ec"
        else:
            line2, line3 = wrap_two_lines(msg, clip_w)
            line3_color = color

        line2_op: Dict[str, Any] = {
            "op": "text",
            "x": clip_x,
            "y": line2_y,
            "text": line2,
            "font": "prop",
            "color": color,
            "clip": [clip_x, line2_y, clip_w, 7],
        }
        text_ops.append((line2_op, estimate_prop_width(line2) > clip_w))

        if line3:
            line3_op: Dict[str, Any] = {
                "op": "text",
                "x": clip_x,
                "y": line3_y,
                "text": line3,
                "font": "prop",
                "color": line3_color,
                "clip": [clip_x, line3_y, clip_w, 7],
            }
            text_ops.append((line3_op, estimate_prop_width(line3) > clip_w))
    else:
        combined = f"{msg}: {extra}" if extra else msg
        line2_op = {
            "op": "text",
            "x": clip_x,
            "y": line2_y,
            "text": combined,
            "font": "prop",
            "color": color,
            "clip": [clip_x, line2_y, clip_w, 7],
        }
        text_ops.append((line2_op, estimate_prop_width(combined) > clip_w))

    # markee supports one active scrolling op per frame, placed last.
    # Prefer scrolling the last overflowing line (e.g. line 3 on 80x24) once,
    # then resting left-aligned with the tail clipped.
    scroll_idx: Optional[int] = None
    for idx, (_op, overflows) in enumerate(text_ops):
        if overflows:
            scroll_idx = idx

    for idx, (op, _overflows) in enumerate(text_ops):
        if idx != scroll_idx:
            ops.append(op)
    if scroll_idx is not None:
        scroll_op = text_ops[scroll_idx][0]
        scroll_op["scroll"] = 1
        scroll_op["speed"] = 22
        ops.append(scroll_op)

    return center_band(ops, h, band_h)


def parse_args() -> argparse.Namespace:
    ap = argparse.ArgumentParser(
        description="Update a running markee display with short AI progress text."
    )
    ap.add_argument(
        "message",
        nargs="?",
        default="",
        help="Short status or commit summary (wraps on 24+ px displays; scrolls once if clipped)",
    )
    ap.add_argument(
        "-d",
        "--detail",
        default=None,
        help="Optional third-line detail on 24+ px tall displays (appended on 16 px displays)",
    )
    ap.add_argument(
        "-s",
        "--state",
        choices=sorted(STATES.keys()),
        default="working",
        help="Visual state (default: working)",
    )
    ap.add_argument(
        "-b",
        "--branch",
        "--header",
        dest="header",
        default=None,
        help="Top-line label (defaults to the active git branch or folder name)",
    )
    ap.add_argument(
        "-p",
        "--progress",
        type=int,
        default=None,
        help="Optional completion percentage (0..100) for a bottom progress bar",
    )
    ap.add_argument(
        "--sound",
        choices=("ding", "chime", "bell", "none"),
        default=None,
        help="Alert sound override (default depends on --state)",
    )
    ap.add_argument("--mute", action="store_true", help="Do not play any alert sound")
    ap.add_argument("--clear", action="store_true", help="Clear the markee display")
    ap.add_argument("--url", default=default_url(), help="markee base URL")
    ap.add_argument("--token", default=os.environ.get("MARKEE_TOKEN"))
    ap.add_argument(
        "--strict",
        action="store_true",
        help="Exit non-zero if markee cannot be reached",
    )
    return ap.parse_args()


def main() -> int:
    args = parse_args()
    base_url = args.url.rstrip("/")

    if not args.clear and not args.message.strip():
        print("update_status.py: provide a status message or --clear", file=sys.stderr)
        return 2

    try:
        if args.clear:
            request(base_url, args.token, "/clear", {})
            return 0

        info = request(base_url, args.token, "/info")
        size = (int(info.get("width", 72)), int(info.get("height", 16)))

        icon, color, default_sound = STATES[args.state]
        header = detect_header() if args.header is None else args.header
        ops = build_ops(header, args.message, args.detail, icon, color, args.progress, size)
        request(base_url, args.token, "/draw", ops)

        sound = default_sound if args.sound is None else (None if args.sound == "none" else args.sound)
        if sound and not args.mute:
            try:
                request(base_url, args.token, f"/alert/{sound}", {})
            except (urllib.error.URLError, OSError, ValueError):
                # Audio may be muted/unavailable; keep the visual update successful.
                pass
    except (urllib.error.URLError, OSError, ValueError, KeyError) as exc:
        if args.strict:
            print(f"update_status.py: {exc}", file=sys.stderr)
            return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
