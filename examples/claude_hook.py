#!/usr/bin/env python3
"""
Claude Code hook for markee: live agent activity on your LED matrix.

Note: This hook is also built directly into the markee binary as
`markee claude-hook` (alias `markee claude-hooks`) with zero Python dependency
and instant startup. This script remains as a Python reference example.

Wire this script to Claude Code's hooks and it queries markee's live
dimensions and font heights via GET /info (2 lines when only header + primary
fit, 3 lines when header + primary + detail fit) to show:
  - READY (blue) on SessionStart
  - Thinking... & prompt/thought context on UserPromptSubmit
  - Live tool activity on PostToolUse (Read N: files, Edit N: files, Ran: command,
    TodoWrite tasks, subagents, plus latest thinking / narration from transcript_path)
  - Tool failure details on PostToolUseFailure
  - NEEDS YOU (orange, with a chime) on Notification or AskUserQuestion
  - DONE with turn duration & action counts (green, with a ding) on Stop,
    auto-clearing after 30s (--clear-after) if nothing else draws

Header row shows PROJECT (or LABEL:PROJECT when --label / MARKEE_LABEL / config.ini
label is set) plus compact R/E/C counters when they fit.

Lines that fit stay static; any overflowing status/detail line scrolls once
(scroll: 1) and then rests left-aligned with the right side clipped. No line
ever scrolls continuously.

Connection & label precedence: CLI flags -> MARKEE_* env vars ->
~/.config/markee/config.ini -> defaults (127.0.0.1:7433). Pass --discover
(or set MARKEE_HOST=auto / host = auto in config.ini) to find a LAN markee
display via mDNS/Bonjour automatically.

The hook never blocks or breaks Claude Code: it gives markee 2 seconds,
ignores every error, and always exits 0.

Setup: add this to ~/.claude/settings.json (or a project's
.claude/settings.json), with the real path to this file:

  {
    "hooks": {
      "SessionStart":       [{"hooks": [{"type": "command", "command": "python3 /path/to/markee/examples/claude_hook.py"}]}],
      "UserPromptSubmit":   [{"hooks": [{"type": "command", "command": "python3 /path/to/markee/examples/claude_hook.py"}]}],
      "PreToolUse":         [{"matcher": "AskUserQuestion", "hooks": [{"type": "command", "command": "python3 /path/to/markee/examples/claude_hook.py"}]}],
      "PostToolUse":        [{"matcher": "*", "hooks": [{"type": "command", "command": "python3 /path/to/markee/examples/claude_hook.py"}]}],
      "PostToolUseFailure": [{"matcher": "*", "hooks": [{"type": "command", "command": "python3 /path/to/markee/examples/claude_hook.py"}]}],
      "Notification":       [{"matcher": "permission_prompt|idle_prompt|elicitation_dialog|agent_needs_input", "hooks": [{"type": "command", "command": "python3 /path/to/markee/examples/claude_hook.py"}]}],
      "Stop":               [{"hooks": [{"type": "command", "command": "python3 /path/to/markee/examples/claude_hook.py"}]}]
    }
  }

Try it without Claude Code:
  echo '{"hook_event_name":"PostToolUse","cwd":"/src/myapp","session_id":"t","tool_name":"Edit","tool_input":{"file_path":"/src/myapp/main.c"}}' | python3 examples/claude_hook.py
"""

import argparse
import json
import os
import re
import select
import socket
import struct
import sys
import tempfile
import time
import urllib.request
from typing import Any, Dict, List, Optional, Tuple

TIMEOUT = 2.0
MDNS_GROUP = "224.0.0.251"
MDNS_PORT = 5353
MDNS_SERVICE = "_markee._tcp.local."
MDNS_CACHE_TTL = 60.0
DEFAULT_SCROLL_SPEED = 26
DEFAULT_MAX_CHARS = 140
DEFAULT_CLEAR_AFTER = 30.0
MAX_TRANSCRIPT_TAIL_BYTES = 65536

# Exact proportional glyph widths (0x20..0x7E) matching markee's FONT5X7 in src/draw.c
PROP_WIDTHS = (
    "3135555233552525535555555522454555555555535555555555555555535355"
    "3555555553443555555555555553135"
)

ALLOWED_3X5 = set("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789 !.:-+/")

EXPLORE_TOOLS = {
    "Read",
    "Glob",
    "Grep",
    "LS",
    "WebFetch",
    "WebSearch",
    "ListMcpResourcesTool",
    "ReadMcpResourceTool",
}

EDIT_TOOLS = {
    "Edit",
    "MultiEdit",
    "Write",
    "NotebookEdit",
}

CMD_TOOLS = {
    "Bash",
}

AGENT_TOOLS = {
    "Task",
    "Agent",
}

ASCII_TRANSLATIONS = str.maketrans({
    "\u2018": "'",
    "\u2019": "'",
    "\u201c": '"',
    "\u201d": '"',
    "\u2013": "-",
    "\u2014": "-",
    "\u2026": "...",
    "\u2022": "-",
    "\u00a0": " ",
})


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
    """Query _markee._tcp.local. via UDP multicast (stdlib only) and return http://ip:port."""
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


def invalidate_mdns_cache() -> None:
    try:
        os.unlink(os.path.join(tempfile.gettempdir(), "markee-mdns-cache.json"))
    except OSError:
        pass


def load_markee_config(config_path: Optional[str] = None, no_config: bool = False) -> Dict[str, str]:
    """Read key=value pairs from markee's config.ini (best-effort, ignores missing/invalid files)."""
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
    """GET path, or POST payload as JSON; returns the parsed reply."""
    headers = {"Authorization": f"Bearer {token}"} if token else {}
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


def state_file_path(session_id: str) -> str:
    safe = re.sub(r"[^A-Za-z0-9_-]", "", session_id)[:64] or "default"
    return os.path.join(tempfile.gettempdir(), f"markee-claude-{safe}.json")


def empty_state(transcript_offset: int = 0) -> Dict[str, Any]:
    return {
        "turn_start": 0.0,
        "transcript_offset": transcript_offset,
        "last_user_input": "",
        "reads": 0,
        "read_files": [],
        "edits": 0,
        "edit_files": [],
        "cmds": 0,
        "last_cmd": "",
        "last_action": "",
        "last_thought": "",
        "last_thought_seq": 0,
        "last_note": "",
        "last_note_seq": 0,
        "seq": 0,
        "current_step": "",
    }


def load_state(path: str) -> Dict[str, Any]:
    state = empty_state()
    try:
        with open(path, encoding="utf-8") as f:
            parsed = json.load(f)
        if isinstance(parsed, dict):
            state.update(parsed)
    except (OSError, ValueError):
        pass
    return state


def save_state(path: str, state: Dict[str, Any]) -> None:
    tmp_path = f"{path}.{os.getpid()}.tmp"
    try:
        with open(tmp_path, "w", encoding="utf-8") as f:
            json.dump(state, f)
        os.replace(tmp_path, path)
    except OSError:
        try:
            os.unlink(tmp_path)
        except OSError:
            pass


def reset_turn_counters(state: Dict[str, Any], now: float = 0.0) -> None:
    state["turn_start"] = now
    state["reads"] = 0
    state["read_files"] = []
    state["edits"] = 0
    state["edit_files"] = []
    state["cmds"] = 0
    state["last_cmd"] = ""
    state["last_action"] = ""
    state["last_thought"] = ""
    state["last_thought_seq"] = 0
    state["last_note"] = ""
    state["last_note_seq"] = 0
    state["current_step"] = ""


def elapsed_text(seconds: float, upper: bool = False) -> str:
    s = max(0, int(seconds))
    if s < 60:
        out = f"{s}s"
    elif s < 3600:
        out = f"{s // 60}m{s % 60:02d}s"
    else:
        out = f"{s // 3600}h{s % 3600 // 60:02d}m"
    return out.upper() if upper else out


def sanitize_3x5(text: str) -> str:
    cleaned = text.translate(ASCII_TRANSLATIONS).replace("_", "-").upper()
    return "".join(ch if ch in ALLOWED_3X5 else "-" for ch in cleaned).strip()


def sanitize_ascii(text: str) -> str:
    cleaned = text.translate(ASCII_TRANSLATIONS)
    collapsed = " ".join(cleaned.split())
    return "".join(ch if 0x20 <= ord(ch) <= 0x7E else "?" for ch in collapsed)


def truncate_text(text: str, max_chars: int) -> str:
    text = sanitize_ascii(text)
    limit = max(16, min(max_chars, 400))
    if len(text) <= limit:
        return text
    cut = text[: limit - 3]
    if " " in cut and cut.rfind(" ") >= limit // 2:
        cut = cut[: cut.rfind(" ")]
    return cut.rstrip(" ,;:-") + "..."


def clean_prose(text: str, max_chars: int, last_paragraph: bool = False) -> str:
    """Strip markdown / code blocks and extract a clean single-line status summary."""
    if not text:
        return ""
    cleaned = re.sub(r"```.*?```", " ", text, flags=re.S)
    cleaned = re.sub(r"\[([^\]]+)\]\([^)]+\)", r"\1", cleaned)
    raw_paragraphs = re.split(r"\n\s*\n", cleaned)
    paragraphs: List[str] = []
    for para in raw_paragraphs:
        lines: List[str] = []
        for line in para.splitlines():
            line = line.strip()
            if not line or set(line) <= set("-=_*| :"):
                continue
            line = re.sub(r"^(?:#{1,6}\s+|[-*+]\s+|\d+\.\s+|>\s+)", "", line)
            line = line.replace("**", "").replace("__", "").replace("`", "")
            line = sanitize_ascii(line)
            if line:
                lines.append(line)
        if lines:
            paragraphs.append(" ".join(lines))
    if not paragraphs:
        return ""
    chosen = paragraphs[-1] if last_paragraph else paragraphs[0]
    return truncate_text(chosen, max_chars)


def measure_prop(text: str) -> int:
    """Exact pixel width matching draw_measure_text(..., 'prop') in src/draw.c."""
    if not text:
        return 0
    total = 0
    last_idx = len(text) - 1
    for idx, ch in enumerate(text):
        if ch == " ":
            total += 3
            continue
        code = ord(ch)
        if 0x20 <= code <= 0x7E:
            gw = int(PROP_WIDTHS[code - 0x20])
        else:
            gw = int(PROP_WIDTHS[ord("?") - 0x20])
        total += gw + (1 if idx < last_idx else 0)
    return total


def wrap_two_lines(text: str, max_px: int) -> Tuple[str, str]:
    """Word-wrap text into at most two lines targeting max_px on the first line."""
    if measure_prop(text) <= max_px:
        return text, ""
    words = text.split()
    if len(words) <= 1:
        return text, ""
    line1_words: List[str] = []
    for idx, word in enumerate(words):
        candidate = " ".join(line1_words + [word])
        if line1_words and measure_prop(candidate) > max_px:
            return " ".join(line1_words), " ".join(words[idx:])
        line1_words.append(word)
    return text, ""


def project_name(event: Dict[str, Any]) -> str:
    path = str(event.get("cwd") or "")
    return os.path.basename(path.rstrip("/\\")) or "CLAUDE"


def extract_target(args: Dict[str, Any], keys: Tuple[str, ...], basename_only: bool = True) -> str:
    for key in keys:
        val = args.get(key)
        if isinstance(val, str) and val.strip():
            s = val.strip()
            if basename_only:
                base = os.path.basename(s.rstrip("/\\"))
                return base or s
            return s
    return ""


def push_recent(items: List[str], item: str, limit: int = 24) -> None:
    if not item:
        return
    if item in items:
        items.remove(item)
    items.insert(0, item)
    del items[limit:]


def format_file_list(files: List[str]) -> str:
    if not files:
        return ""
    shown = files[:2]
    extra = len(files) - len(shown)
    if extra > 0:
        return ", ".join(shown) + f", +{extra}"
    return ", ".join(shown)


def format_counts_header(state: Dict[str, Any]) -> str:
    parts: List[str] = []
    if state.get("reads", 0) > 0:
        parts.append(f"{state['reads']}R")
    if state.get("edits", 0) > 0:
        parts.append(f"{state['edits']}E")
    if state.get("cmds", 0) > 0:
        parts.append(f"{state['cmds']}C")
    return " ".join(parts)


def format_turn_summary(state: Dict[str, Any]) -> str:
    parts: List[str] = []
    reads = int(state.get("reads", 0))
    edits = int(state.get("edits", 0))
    cmds = int(state.get("cmds", 0))
    if reads:
        parts.append(f"{reads} read")
    if edits:
        parts.append(f"{edits} edit")
    if cmds:
        parts.append(f"{cmds} cmd")
    return ", ".join(parts)


def is_self_markee_tool(name: str, args: Dict[str, Any]) -> bool:
    """Avoid clobbering an explicit markee update triggered by Claude itself."""
    if name.startswith(("markee_", "mcp__markee__")):
        return True
    if name == "Bash":
        cmd = str(args.get("command") or "")
        if "update_status.py" in cmd or re.search(r"\bmarkee\s+(?:say|notify|draw|gif|timer|clock|clear)\b", cmd):
            return True
    return False


def sync_transcript(event: Dict[str, Any], state: Dict[str, Any], max_chars: int) -> None:
    """Incrementally tail Claude Code's transcript_path JSONL for thinking & text updates."""
    path = event.get("transcript_path")
    if not isinstance(path, str) or not path:
        return
    try:
        size = os.path.getsize(path)
    except OSError:
        return

    offset = int(state.get("transcript_offset") or 0)
    if offset > size:
        offset = 0

    skip_partial = False
    if offset == 0 and size > MAX_TRANSCRIPT_TAIL_BYTES:
        offset = size - MAX_TRANSCRIPT_TAIL_BYTES
        skip_partial = True

    if offset == size:
        return

    try:
        with open(path, "rb") as f:
            f.seek(offset)
            chunk = f.read()
    except OSError:
        return

    last_nl = chunk.rfind(b"\n")
    if last_nl < 0:
        return

    complete = chunk[: last_nl + 1]
    state["transcript_offset"] = offset + last_nl + 1

    lines = complete.decode("utf-8", errors="replace").splitlines()
    if skip_partial and lines:
        lines = lines[1:]

    seq = int(state.get("seq") or 0)
    for line in lines:
        line = line.strip()
        if not line:
            continue
        try:
            entry = json.loads(line)
        except ValueError:
            continue
        if not isinstance(entry, dict):
            continue

        msg = entry.get("message")
        if not isinstance(msg, dict):
            continue
        role = str(msg.get("role") or entry.get("type") or "")
        if role != "assistant":
            continue
        content = msg.get("content")
        if isinstance(content, str):
            cleaned = clean_prose(content, max_chars)
            if cleaned:
                seq += 1
                state["last_note"] = cleaned
                state["last_note_seq"] = seq
        elif isinstance(content, list):
            for block in content:
                if not isinstance(block, dict):
                    continue
                btype = str(block.get("type") or "")
                if btype == "thinking":
                    cleaned = clean_prose(str(block.get("thinking") or ""), max_chars, last_paragraph=True)
                    if cleaned:
                        seq += 1
                        state["last_thought"] = cleaned
                        state["last_thought_seq"] = seq
                elif btype == "text":
                    cleaned = clean_prose(str(block.get("text") or ""), max_chars)
                    if cleaned:
                        seq += 1
                        state["last_note"] = cleaned
                        state["last_note_seq"] = seq
    state["seq"] = seq


def best_detail(state: Dict[str, Any]) -> str:
    """Pick the most relevant context line for row 3 (narration > thought > step > prompt)."""
    note_seq = int(state.get("last_note_seq", 0))
    thought_seq = int(state.get("last_thought_seq", 0))
    note = str(state.get("last_note") or "")
    thought = str(state.get("last_thought") or "")

    if note and note_seq >= thought_seq:
        return note
    if thought:
        return thought
    if note:
        return note
    if state.get("current_step"):
        return str(state["current_step"])
    return str(state.get("last_user_input") or "")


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
    if top == 0:
        return ops
    for op in ops:
        if "y" in op:
            op["y"] += top
        if "clip" in op:
            op["clip"][1] += top
    return ops


def build_header(project: str, label: str, counts_tag: str, clip_w: int) -> str:
    proj = sanitize_3x5(project)
    lbl = sanitize_3x5(label)
    tag = sanitize_3x5(counts_tag)
    max_chars = max(1, clip_w // 4)
    base = f"{lbl}:{proj}" if (lbl and proj) else (lbl or proj)
    if tag and base:
        combined = f"{base} {tag}"
        if len(combined) <= max_chars:
            return combined
        if lbl and proj:
            prefix = f"{lbl}:"
            avail = max_chars - len(prefix) - len(tag) - 1
            if avail >= 3:
                return f"{prefix}{proj[:avail].rstrip('- ')} {tag}"
            if len(base) <= max_chars:
                return base
            avail_no_tag = max_chars - len(prefix)
            if avail_no_tag >= 3:
                return f"{prefix}{proj[:avail_no_tag].rstrip('- ')}"
            return lbl
        avail = max_chars - len(tag) - 1
        if avail >= 4:
            return f"{base[:avail].rstrip('- ')} {tag}"
    return base or tag


def screen(
    project: str,
    label: str,
    counts_tag: str,
    icon: str,
    color: str,
    primary: str,
    detail: str,
    size: Tuple[int, int],
    scroll_speed: int,
    max_chars: int,
    font_heights: Tuple[int, int] = (5, 9),
) -> List[Dict[str, Any]]:
    """Build /draw ops sized dynamically to markee's GET /info dimensions & font heights.

    Computes whether 2 lines (header + primary) or 3 lines (header + primary + detail/wrap)
    fit based on the live display height and the small/prop font heights from GET /info.

    Overflowing lines never scroll continuously: at most one line gets
    scroll: 1 (single pass, then rests left-aligned with right side clipped),
    and all other lines are statically clipped on the right.
    """
    w, h = size
    small_h, prop_h = font_heights
    clip_x = 12
    clip_w = max(8, w - clip_x - 1)
    hdr_y = 1
    line2_y = hdr_y + small_h + 1
    line3_y = line2_y + prop_h + 1
    band2_h = line2_y + prop_h
    band3_h = line3_y + prop_h
    three_line = h >= band3_h
    band_h = band3_h if three_line else band2_h
    icon_y = max(0, (band_h - 8) // 2)

    ops: List[Dict[str, Any]] = [
        {"op": "clear"},
        {"op": "icon", "name": icon, "x": 2, "y": icon_y, "color": color},
    ]

    hdr = build_header(project, label, counts_tag, clip_w)
    if hdr:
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

    msg = truncate_text(primary, max_chars)
    extra = truncate_text(detail, max_chars) if detail else ""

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
        text_ops.append((line2_op, measure_prop(line2) > clip_w))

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
            text_ops.append((line3_op, measure_prop(line3) > clip_w))
    else:
        line2_op = {
            "op": "text",
            "x": clip_x,
            "y": line2_y,
            "text": msg,
            "font": "prop",
            "color": color,
            "clip": [clip_x, line2_y, clip_w, prop_h],
        }
        text_ops.append((line2_op, measure_prop(msg) > clip_w))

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
        scroll_op["speed"] = max(5, min(scroll_speed, 120))
        ops.append(scroll_op)

    return center_band(ops, h, band_h)


def record_tool_activity(
    tname: str,
    targs: Dict[str, Any],
    error: str,
    state: Dict[str, Any],
    max_chars: int,
) -> Tuple[str, str, str, str]:
    """Update turn counters for a Claude Code tool and return (icon, color, primary, detail)."""
    if error:
        err_detail = truncate_text(error, max_chars)
        primary = f"{tname}: failed" if tname else "Tool failed"
        state["last_action"] = primary
        return "cross", "#ff6644", primary, err_detail

    if tname in EXPLORE_TOOLS:
        state["reads"] = int(state.get("reads", 0)) + 1
        target = extract_target(targs, ("file_path", "path", "notebook_path"), basename_only=True) or extract_target(
            targs, ("pattern", "query", "url"), basename_only=False
        )
        files = list(state.get("read_files") or [])
        push_recent(files, target)
        state["read_files"] = files
        n = state["reads"]
        file_str = format_file_list(files)
        primary = f"Read {n}: {file_str}" if file_str else f"Explored {n}"
        state["last_action"] = primary
        return "bolt", "#55ccff", primary, best_detail(state)

    if tname in EDIT_TOOLS:
        state["edits"] = int(state.get("edits", 0)) + 1
        target = extract_target(targs, ("file_path", "notebook_path", "path"), basename_only=True)
        files = list(state.get("edit_files") or [])
        push_recent(files, target)
        state["edit_files"] = files
        n = state["edits"]
        file_str = format_file_list(files)
        primary = f"Edit {n}: {file_str}" if file_str else f"Edited {n}"
        state["last_action"] = primary
        return "bolt", "#ffb000", primary, best_detail(state)

    if tname in CMD_TOOLS:
        state["cmds"] = int(state.get("cmds", 0)) + 1
        cmd = str(targs.get("command") or "").strip()
        desc = str(targs.get("description") or "").strip()
        shown = cmd or desc or tname
        state["last_cmd"] = truncate_text(shown, max_chars)
        primary = f"Ran: {shown}"
        state["last_action"] = primary
        detail = desc if (cmd and desc and desc.lower() != cmd.lower()) else best_detail(state)
        return "play", "#44aaff", primary, detail

    if tname == "TodoWrite":
        todos = targs.get("todos")
        active = ""
        if isinstance(todos, list):
            for item in todos:
                if isinstance(item, dict) and item.get("status") == "in_progress":
                    active = str(item.get("activeForm") or item.get("content") or "")
                    break
            if not active:
                for item in reversed(todos):
                    if isinstance(item, dict) and item.get("status") == "completed":
                        active = str(item.get("content") or "")
                        break
        if active:
            state["current_step"] = truncate_text(active, max_chars)
            state["last_action"] = state["current_step"]
            return "bolt", "#ffb000", state["current_step"], best_detail(state)

    if tname in AGENT_TOOLS:
        role = str(targs.get("description") or targs.get("subagent_type") or tname).strip()
        primary = f"Agent: {role}"
        state["last_action"] = primary
        return "star", "#33ddff", primary, best_detail(state)

    clean_name = tname.split("__")[-1] if "__" in tname else tname
    primary = f"Ran {clean_name}" if clean_name else "Working"
    state["last_action"] = primary
    return "bolt", "#ffb000", primary, best_detail(state)


def handle(
    event: Dict[str, Any],
    base_url: str,
    token: Optional[str],
    label: str,
    mute: bool,
    scroll_speed: int,
    max_chars: int,
    clear_after: float = DEFAULT_CLEAR_AFTER,
) -> None:
    name = str(event.get("hook_event_name") or "")
    if not name:
        return

    project = project_name(event)
    session_id = str(event.get("session_id") or "")
    spath = state_file_path(session_id)
    state = load_state(spath)
    now = time.time()
    sound: Optional[str] = None
    counts_tag = ""

    if name == "SessionStart":
        state = empty_state()
        save_state(spath, state)
        icon, color, primary, detail = "star", "#44aaff", "READY", ""

    elif name == "UserPromptSubmit":
        sync_transcript(event, state, max_chars)
        reset_turn_counters(state, now=now)
        prompt = clean_prose(str(event.get("prompt") or ""), max_chars)
        if prompt:
            state["last_user_input"] = prompt
        save_state(spath, state)
        icon, color, primary, detail = "clock", "#ffb000", "Thinking...", prompt

    elif name == "PreToolUse":
        tname = str(event.get("tool_name") or "")
        if tname != "AskUserQuestion":
            return
        targs = event.get("tool_input") if isinstance(event.get("tool_input"), dict) else {}
        q_text = ""
        questions = targs.get("questions")
        if isinstance(questions, list) and questions and isinstance(questions[0], dict):
            q_text = clean_prose(str(questions[0].get("question") or ""), max_chars)
        icon, color, primary, detail, sound = "bell", "#ff8833", "NEEDS YOU", q_text, "chime"
        counts_tag = format_counts_header(state)

    elif name in ("PostToolUse", "PostToolUseFailure"):
        tname = str(event.get("tool_name") or "")
        targs = event.get("tool_input") if isinstance(event.get("tool_input"), dict) else {}
        if is_self_markee_tool(tname, targs):
            return
        sync_transcript(event, state, max_chars)
        if not state.get("turn_start"):
            state["turn_start"] = now
        err = str(event.get("error") or ("Tool failed" if name == "PostToolUseFailure" else ""))
        icon, color, primary, detail = record_tool_activity(tname, targs, err, state, max_chars)
        save_state(spath, state)
        counts_tag = format_counts_header(state)

    elif name == "Notification":
        msg = clean_prose(str(event.get("message") or event.get("title") or ""), max_chars)
        icon, color, primary, detail, sound = "bell", "#ff8833", "NEEDS YOU", msg, "chime"
        counts_tag = format_counts_header(state)

    elif name == "Stop":
        sync_transcript(event, state, max_chars)
        took = ""
        if state.get("turn_start"):
            took = " " + elapsed_text(now - float(state["turn_start"]), upper=True)
        counts_tag = format_counts_header(state)
        summary = (
            format_turn_summary(state)
            or clean_prose(str(event.get("last_assistant_message") or ""), max_chars)
            or str(state.get("last_note") or "")
        )
        icon, color, primary, detail, sound = "check", "#22ee88", "DONE" + took, summary, "ding"
        reset_turn_counters(state, now=0.0)
        save_state(spath, state)

    else:
        return

    info = request(base_url, token, "/info")
    size = (int(info["width"]), int(info["height"]))
    font_heights = font_heights_from_info(info)
    ops = screen(project, label, counts_tag, icon, color, primary, detail, size, scroll_speed, max_chars, font_heights)
    draw_path = f"/draw?clear_after={min(float(clear_after), 86400.0):g}" if (name == "Stop" and clear_after > 0) else "/draw"
    request(base_url, token, draw_path, ops)
    if sound and not mute:
        request(base_url, token, f"/alert/{sound}", {})


def main() -> int:
    parser = argparse.ArgumentParser(description="Claude Code hook that shows live agent status on markee")
    parser.add_argument("--url", default=None, help="markee base URL (default: MARKEE_URL or MARKEE_HOST:MARKEE_PORT)")
    parser.add_argument(
        "--discover",
        nargs="?",
        const="",
        default=None,
        metavar="NAME",
        help="Auto-discover a LAN markee display via mDNS/Bonjour (optional name filter)",
    )
    parser.add_argument("--token", default=None, help="Optional markee Bearer token (or MARKEE_TOKEN / config.ini)")
    parser.add_argument("--label", default=None, help="Preferred computer/sender label (or MARKEE_LABEL / config.ini)")
    parser.add_argument("--no-label", action="store_true", help="Suppress label from env or config.ini")
    parser.add_argument("--config", default=None, help="Path to markee config.ini")
    parser.add_argument("--no-config", action="store_true", help="Ignore ~/.config/markee/config.ini")
    parser.add_argument("--mute", action="store_true", help="No sounds")
    parser.add_argument(
        "--speed",
        type=int,
        default=DEFAULT_SCROLL_SPEED,
        help="Single-pass scroll speed in px/s for overflowing lines (default: 26)",
    )
    parser.add_argument(
        "--max-chars",
        type=int,
        default=DEFAULT_MAX_CHARS,
        help="Maximum characters per status line (default: 140)",
    )
    parser.add_argument(
        "--clear-after",
        type=float,
        default=DEFAULT_CLEAR_AFTER,
        help="Seconds to auto-clear the Stop screen if nothing else draws (default: 30, 0 disables)",
    )
    try:
        args = parser.parse_args()
    except SystemExit:  # argparse exits 2, which would block a prompt or keep Claude from stopping
        return 0

    try:
        parsed = json.load(sys.stdin)
        if isinstance(parsed, dict):
            cfg = load_markee_config(args.config, args.no_config)
            token = args.token if args.token is not None else (os.environ.get("MARKEE_TOKEN") or cfg.get("token") or None)
            if args.no_label:
                label = ""
            elif args.label is not None:
                label = args.label
            else:
                label = os.environ.get("MARKEE_LABEL") or cfg.get("label") or ""

            cfg_host = os.environ.get("MARKEE_HOST") or cfg.get("host") or ""
            used_mdns = args.discover is not None or (
                args.url is None and not os.environ.get("MARKEE_URL") and cfg_host.lower() in ("auto", "discover")
            )
            if args.url:
                base_url = args.url.rstrip("/")
            elif args.discover is not None:
                base_url = discover_mdns_url(args.discover or None) or ""
            else:
                base_url = default_url(cfg)
            if base_url:
                try:
                    handle(parsed, base_url, token, label, args.mute, args.speed, args.max_chars, args.clear_after)
                except Exception:  # noqa: BLE001 - retry once with fresh mDNS lookup if cached IP changed
                    if used_mdns:
                        invalidate_mdns_cache()
                        fresh = discover_mdns_url(args.discover or None)
                        if fresh and fresh != base_url:
                            handle(parsed, fresh, token, label, args.mute, args.speed, args.max_chars, args.clear_after)
    except Exception:  # noqa: BLE001 - a display problem must never disturb Claude Code
        pass
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
