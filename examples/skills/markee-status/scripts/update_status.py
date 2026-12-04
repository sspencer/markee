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
import select
import socket
import struct
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request
from typing import Any, Dict, List, Optional, Tuple

TIMEOUT = 2.0
MDNS_GROUP = "224.0.0.251"
MDNS_PORT = 5353
MDNS_SERVICE = "_markee._tcp.local."
MDNS_CACHE_TTL = 60.0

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


def _mdns_decode_name(pkt: bytes, offset: int) -> Tuple[str, int]:
    labels: List[str] = []
    cur = offset
    end_pos = offset
    jumped = False
    jumps = 0
    while cur < len(pkt):
        tag = pkt[cur]
        if tag == 0:
            if not jumped:
                end_pos = cur + 1
            return ".".join(labels), end_pos
        if (tag & 0xC0) == 0xC0:
            if cur + 1 >= len(pkt) or jumps > 16:
                return "", len(pkt)
            target = ((tag & 0x3F) << 8) | pkt[cur + 1]
            if not jumped:
                end_pos = cur + 2
                jumped = True
            cur = target
            jumps += 1
            continue
        cur += 1
        if cur + tag > len(pkt):
            return "", len(pkt)
        labels.append(pkt[cur : cur + tag].decode("utf-8", errors="replace"))
        cur += tag
    return "", len(pkt)


def discover_mdns_url(name_filter: Optional[str] = None, timeout: float = 0.8) -> Optional[str]:
    cache_path = os.path.join(tempfile.gettempdir(), "markee-mdns-cache.json")
    cache_key = (name_filter or "").lower()
    try:
        with open(cache_path, encoding="utf-8") as f:
            cached = json.load(f)
        if (
            isinstance(cached, dict)
            and cached.get("key") == cache_key
            and time.time() - float(cached.get("ts", 0)) < MDNS_CACHE_TTL
            and isinstance(cached.get("url"), str)
        ):
            return cached["url"]
    except (OSError, ValueError):
        pass

    qname = b"".join(bytes([len(p)]) + p.encode("ascii") for p in MDNS_SERVICE.rstrip(".").split(".")) + b"\x00"
    query = struct.pack("!HHHHHH", os.getpid() & 0xFFFF, 0, 1, 0, 0, 0) + qname + struct.pack("!HH", 12, 0x8001)

    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM, socket.IPPROTO_UDP)
    try:
        sock.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_TTL, 255)
        sock.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_LOOP, 1)
        sock.setblocking(False)
        try:
            sock.sendto(query, (MDNS_GROUP, MDNS_PORT))
        except OSError:
            sock.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_IF, socket.inet_aton("127.0.0.1"))
            sock.sendto(query, (MDNS_GROUP, MDNS_PORT))

        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            remaining = max(0.01, deadline - time.monotonic())
            ready, _, _ = select.select([sock], [], [], min(0.15, remaining))
            if not ready:
                continue
            data, src = sock.recvfrom(1500)
            if len(data) < 12:
                continue
            _txid, flags, qd, an, ns, ar = struct.unpack("!HHHHHH", data[:12])
            if not (flags & 0x8000):
                continue
            pos = 12
            for _ in range(qd):
                _, pos = _mdns_decode_name(data, pos)
                pos += 4
            srv_host = ""
            srv_port = 0
            inst_name = ""
            a_map: Dict[str, str] = {}
            for _ in range(an + ns + ar):
                rr_name, pos = _mdns_decode_name(data, pos)
                if pos + 10 > len(data):
                    break
                rtype, _rclass, ttl, rdlen = struct.unpack("!HHIH", data[pos : pos + 10])
                pos += 10
                rdata_off = pos
                pos += rdlen
                if ttl == 0 or pos > len(data):
                    continue
                if rtype == 33 and rr_name.lower().endswith("." + MDNS_SERVICE.rstrip(".")):
                    if rdlen >= 6:
                        _prio, _wt, srv_port = struct.unpack("!HHH", data[rdata_off : rdata_off + 6])
                        srv_host, _ = _mdns_decode_name(data, rdata_off + 6)
                        inst_name = rr_name[: -(len(MDNS_SERVICE.rstrip(".")) + 1)]
                elif rtype == 1 and rdlen == 4:
                    a_map[rr_name.lower()] = socket.inet_ntoa(data[rdata_off : rdata_off + 4])
            if srv_port > 0:
                if name_filter and name_filter.lower() not in inst_name.lower() and name_filter.lower() not in srv_host.lower():
                    continue
                ip = a_map.get(srv_host.lower()) or src[0]
                url = f"http://{ip}:{srv_port}"
                try:
                    with open(cache_path, "w", encoding="utf-8") as f:
                        json.dump({"key": cache_key, "url": url, "ts": time.time()}, f)
                except OSError:
                    pass
                return url
    except OSError:
        return None
    finally:
        sock.close()
    return None


def load_markee_config(config_path: Optional[str] = None, no_config: bool = False) -> Dict[str, str]:
    if no_config:
        return {}
    path = config_path
    if not path:
        xdg = os.environ.get("XDG_CONFIG_HOME")
        if xdg:
            path = os.path.join(xdg, "markee", "config.ini")
        else:
            home = os.path.expanduser("~")
            if home:
                path = os.path.join(home, ".config", "markee", "config.ini")
    if not path:
        return {}
    out: Dict[str, str] = {}
    try:
        with open(path, encoding="utf-8") as f:
            for raw in f:
                line = raw.strip()
                if not line or line.startswith(("#", ";", "[")) or "=" not in line:
                    continue
                k, v = line.split("=", 1)
                k = k.strip().lower()
                v = v.strip()
                if len(v) >= 2 and v[0] == v[-1] and v[0] in ("'", '"'):
                    v = v[1:-1]
                else:
                    for comment_ch in (";", " #"):
                        if comment_ch in v:
                            v = v.split(comment_ch, 1)[0].strip()
                if k:
                    out[k] = v
    except OSError:
        pass
    return out


def default_url(cfg: Optional[Dict[str, str]] = None) -> str:
    if os.environ.get("MARKEE_URL"):
        return os.environ["MARKEE_URL"].rstrip("/")
    cfg = cfg or {}
    host = os.environ.get("MARKEE_HOST") or cfg.get("host") or "127.0.0.1"
    if host in ("0.0.0.0", ""):
        host = "127.0.0.1"
    elif host == "::":
        host = "::1"
    if host.lower() in ("auto", "discover"):
        found = discover_mdns_url()
        if found:
            return found
    port = os.environ.get("MARKEE_PORT") or cfg.get("port") or "7433"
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


# Common Unicode punctuation mapped to clean ASCII so bitmap fonts don't emit '?'.
ASCII_TRANSLIT = str.maketrans({
    "\u2014": "-",
    "\u2013": "-",
    "\u2012": "-",
    "\u2212": "-",
    "\u2018": "'",
    "\u2019": "'",
    "\u201c": '"',
    "\u201d": '"',
    "\u2026": "...",
    "\u2192": "->",
    "\u2190": "<-",
    "\u00d7": "x",
    "\u2022": "*",
    "\u2713": "ok",
    "\u2714": "ok",
    "\u2717": "x",
    "\u2718": "x",
    "\u00a0": " ",
})


def sanitize_ascii(text: str) -> str:
    """Collapse whitespace and transliterate/replace non-ASCII with printable ASCII."""
    collapsed = " ".join(text.translate(ASCII_TRANSLIT).split())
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


def combine_two_line(msg: str, extra: str, max_px: int) -> str:
    """Combine primary message and --detail for 2-line displays without redundant bloat."""
    if not extra:
        return msg
    if not msg:
        return extra
    combined = f"{msg}: {extra}"
    if estimate_prop_width(combined) <= max_px:
        return combined
    # If msg and extra overlap significantly (e.g. "Commit rgb() parser" +
    # "Support CSS rgb() color strings"), prefer the more specific detail alone
    # rather than scrolling a redundant 55-char concatenation on a 72px panel.
    msg_words = {w.strip("():,.-").lower() for w in msg.split() if len(w.strip("():,.-")) >= 3}
    extra_words = {w.strip("():,.-").lower() for w in extra.split() if len(w.strip("():,.-")) >= 3}
    if msg_words and (msg_words & extra_words) and len(extra) >= len(msg):
        return extra
    return combined


def font_heights_from_info(info: Dict[str, Any]) -> Tuple[int, int]:
    """Return (small_h, prop_h) from GET /info 'fonts', with 5/9 fallbacks."""
    fonts = info.get("fonts") if isinstance(info, dict) else None
    small_h, prop_h = 5, 9
    if isinstance(fonts, dict):
        sm = fonts.get("small")
        if isinstance(sm, dict) and isinstance(sm.get("height"), int) and sm["height"] > 0:
            small_h = sm["height"]
        pr = fonts.get("prop") or fonts.get("medium")
        if isinstance(pr, dict) and isinstance(pr.get("height"), int) and pr["height"] > 0:
            prop_h = pr["height"]
    return small_h, prop_h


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
    font_heights: Tuple[int, int] = (5, 9),
) -> List[Dict[str, Any]]:
    w, h = size
    small_h, prop_h = font_heights
    clip_x = 12
    clip_w = max(8, w - clip_x - 1)
    pct = max(0, min(100, progress)) if progress is not None else None
    bar_h = 2
    band3_plain = 1 + small_h + 1 + prop_h + 1 + prop_h
    band3_bar = small_h + 1 + prop_h + 1 + prop_h + 1 + bar_h
    band2_plain = 1 + small_h + 1 + prop_h
    band2_bar = small_h + 1 + prop_h + 1 + bar_h
    three_line = h >= (band3_bar if pct is not None else band3_plain)

    hdr = sanitize_3x5(header)
    raw_lines = [part.strip() for part in message.splitlines() if part.strip()]
    msg = sanitize_ascii(raw_lines[0] if raw_lines else message)
    extra = sanitize_ascii(detail) if detail is not None else (
        sanitize_ascii(" ".join(raw_lines[1:])) if len(raw_lines) > 1 else ""
    )

    if three_line:
        if pct is not None:
            band_h = band3_bar
            hdr_y = 0
            line2_y = hdr_y + small_h + 1
            line3_y = line2_y + prop_h + 1
            bar_y = line3_y + prop_h + 1
            icon_y = max(0, (bar_y - 8) // 2)
        else:
            band_h = band3_plain
            hdr_y = 1
            line2_y = hdr_y + small_h + 1
            line3_y = line2_y + prop_h + 1
            bar_y = band_h
            icon_y = max(0, (band_h - 8) // 2)
    else:
        if pct is not None and h >= band2_bar:
            band_h = band2_bar
            hdr_y = 0
            line2_y = hdr_y + small_h + 1
            line3_y = 0
            bar_y = line2_y + prop_h + 1
            icon_y = max(0, (bar_y - 8) // 2)
        elif pct is not None:
            band_h = min(h, band2_plain)
            hdr_y = 0
            line2_y = hdr_y + small_h + 1
            line3_y = 0
            bar_y = max(0, band_h - bar_h)
            icon_y = max(0, (bar_y - 8) // 2)
        else:
            band_h = band2_plain
            hdr_y = 1
            line2_y = hdr_y + small_h + 1
            line3_y = 0
            bar_y = band_h
            icon_y = max(0, (band_h - 8) // 2)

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
                "clip": [clip_x, hdr_y, clip_w, small_h],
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
            "clip": [clip_x, line2_y, clip_w, prop_h],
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
                "clip": [clip_x, line3_y, clip_w, prop_h],
            }
            text_ops.append((line3_op, estimate_prop_width(line3) > clip_w))
    else:
        combined = combine_two_line(msg, extra, clip_w)
        line2_op = {
            "op": "text",
            "x": clip_x,
            "y": line2_y,
            "text": combined,
            "font": "prop",
            "color": color,
            "clip": [clip_x, line2_y, clip_w, prop_h],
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


def _states_help_epilog() -> str:
    lines = ["states:"]
    for name, (icon, color, sound) in STATES.items():
        snd = sound or "none"
        lines.append(f"  {name:<8} icon={icon:<5} color={color} sound={snd}")
    return "\n".join(lines)


def parse_args() -> argparse.Namespace:
    ap = argparse.ArgumentParser(
        description="Update a running markee display with short AI progress text.",
        epilog=_states_help_epilog(),
        formatter_class=argparse.RawDescriptionHelpFormatter,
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
    ap.add_argument("--url", default=None, help="markee base URL")
    ap.add_argument(
        "--discover",
        nargs="?",
        const="",
        default=None,
        metavar="NAME",
        help="Auto-discover a LAN markee display via mDNS/Bonjour",
    )
    ap.add_argument("--token", default=None, help="Bearer token (or MARKEE_TOKEN / config.ini)")
    ap.add_argument("--label", default=None, help="Preferred machine/sender label (or MARKEE_LABEL / config.ini)")
    ap.add_argument("--no-label", action="store_true", help="Suppress label from env or config.ini")
    ap.add_argument("--config", default=None, help="Path to markee config.ini")
    ap.add_argument("--no-config", action="store_true", help="Ignore ~/.config/markee/config.ini")
    ap.add_argument(
        "--strict",
        action="store_true",
        help="Exit non-zero if markee cannot be reached",
    )
    return ap.parse_args()


def main() -> int:
    args = parse_args()
    cfg = load_markee_config(args.config, args.no_config)
    token = args.token if args.token is not None else (os.environ.get("MARKEE_TOKEN") or cfg.get("token") or None)
    if args.no_label:
        label = ""
    elif args.label is not None:
        label = args.label
    else:
        label = os.environ.get("MARKEE_LABEL") or cfg.get("label") or ""

    if args.url:
        base_url = args.url.rstrip("/")
    elif args.discover is not None:
        base_url = (discover_mdns_url(args.discover or None) or "").rstrip("/")
    else:
        base_url = default_url(cfg).rstrip("/")

    if not base_url:
        return 1 if args.strict else 0

    if not args.clear and not args.message.strip():
        print("update_status.py: provide a status message or --clear", file=sys.stderr)
        return 2

    try:
        if args.clear:
            request(base_url, token, "/clear", {})
            return 0

        info = request(base_url, token, "/info")
        size = (int(info.get("width", 72)), int(info.get("height", 16)))
        font_heights = font_heights_from_info(info)

        icon, color, default_sound = STATES[args.state]
        header = detect_header() if args.header is None else args.header
        if label:
            header = f"{label}:{header}" if header else label
        ops = build_ops(header, args.message, args.detail, icon, color, args.progress, size, font_heights)
        request(base_url, token, "/draw", ops)

        sound = default_sound if args.sound is None else (None if args.sound == "none" else args.sound)
        if sound and not args.mute:
            try:
                request(base_url, token, f"/alert/{sound}", {})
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
