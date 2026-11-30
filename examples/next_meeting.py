#!/usr/bin/env python3
"""
Next meeting for markee, from any calendar that exports iCalendar (.ics).

Shows the title of your next meeting and when it starts. Within the last
hour it switches to a live countdown (red in the last five minutes), flashes
a two-minute warning with a bell, and plays a chime when the meeting starts.
During a meeting it counts down, in green, to the end.

Point it at an .ics file or URL. Google Calendar: Settings > your calendar >
"Secret address in iCal format". Outlook: Settings > Calendar > Shared
calendars > Publish a calendar > ICS link. Apple Calendar: File > Export.
The calendar is re-read every 5 minutes.

Handles time zones, all-day events (skipped), cancelled events, and daily and
weekly repeats with exceptions; other repeat rules show only their first date.

Zero external Python dependencies (stdlib only).

Usage:
  python3 examples/next_meeting.py --ics ~/calendar.ics
  python3 examples/next_meeting.py --ics "https://calendar.google.com/calendar/ical/.../basic.ics"
"""

import argparse
import json
import os
import sys
import time
import urllib.error
import urllib.request
from datetime import datetime, timedelta, timezone
from zoneinfo import ZoneInfo, ZoneInfoNotFoundError
import re
from typing import Any, Dict, List, Optional, Tuple

DAYS = ["MO", "TU", "WE", "TH", "FR", "SA", "SU"]
LOOKAHEAD = timedelta(days=8)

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
        body: Dict[str, Any] = {"text": text, "color": color, "border": color, "ttl": 5.0}
        if sound:
            body["sound"] = sound
        self.request("/notify", body)


Props = Dict[str, List[Tuple[Dict[str, str], str]]]  # NAME -> [(params, value), ...]


def read_ics(source: str) -> str:
    if re.match(r"^(https?|webcal)://", source):
        url = "https://" + source[len("webcal://"):] if source.startswith("webcal://") else source
        req = urllib.request.Request(url, headers={"User-Agent": "markee-next-meeting-example"})
        with urllib.request.urlopen(req, timeout=20) as resp:
            return resp.read().decode("utf-8", errors="replace")
    with open(os.path.expanduser(source), encoding="utf-8", errors="replace") as f:
        return f.read()


def parse_events(text: str) -> List[Props]:
    lines: List[str] = []
    for raw in text.splitlines():
        if raw[:1] in (" ", "\t") and lines:
            lines[-1] += raw[1:]  # folded continuation line
        else:
            lines.append(raw)
    events, cur, depth = [], None, 0
    for line in lines:
        if line == "BEGIN:VEVENT":
            cur, depth = {}, 0
        elif line == "END:VEVENT" and cur is not None:
            events.append(cur)
            cur = None
        elif cur is not None:
            if line.startswith("BEGIN:"):
                depth += 1  # skip nested blocks such as VALARM
            elif line.startswith("END:"):
                depth -= 1
            elif depth == 0 and ":" in line:
                # shortcut: a quoted parameter value containing ":" is not supported; none of the big calendars emit one
                head, _, value = line.partition(":")
                name, *params = head.split(";")
                cur.setdefault(name.upper(), []).append(
                    ({k.upper(): v.strip('"') for k, _, v in (p.partition("=") for p in params)}, value))
    return events


def first(ev: Props, name: str) -> Optional[Tuple[Dict[str, str], str]]:
    return ev[name][0] if name in ev else None


def parse_dt(params: Dict[str, str], value: str) -> Optional[datetime]:
    """An aware datetime, or None for an all-day date."""
    value = value.strip()
    if params.get("VALUE") == "DATE" or len(value) == 8:
        return None
    if value.endswith("Z"):
        return datetime.strptime(value[:-1], "%Y%m%dT%H%M%S").replace(tzinfo=timezone.utc)
    naive = datetime.strptime(value, "%Y%m%dT%H%M%S")
    if "TZID" in params:
        try:
            return naive.replace(tzinfo=ZoneInfo(params["TZID"]))
        except (ZoneInfoNotFoundError, ValueError):
            pass  # Windows zone names such as "Pacific Standard Time": treat as local time
    return naive.astimezone()  # floating time: the computer's zone


def parse_duration(value: str) -> timedelta:
    m = re.match(r"^([+-])?P(?:(\d+)W)?(?:(\d+)D)?(?:T(?:(\d+)H)?(?:(\d+)M)?(?:(\d+)S)?)?$", value.strip())
    if not m:
        return timedelta(0)
    sign = -1 if m.group(1) == "-" else 1
    w, d, h, mi, s = (int(g or 0) for g in m.groups()[1:])
    return sign * timedelta(weeks=w, days=d, hours=h, minutes=mi, seconds=s)


def unescape(s: str) -> str:
    return re.sub(r"\\([nN,;\\])", lambda m: " " if m.group(1) in "nN" else m.group(1), s)


def repeats(start: datetime, rule: str, until_limit: datetime) -> List[datetime]:
    """Start times of a repeating event up to until_limit (DAILY and WEEKLY rules)."""
    r = dict(p.partition("=")[::2] for p in rule.upper().split(";") if "=" in p)
    freq, interval = r.get("FREQ"), max(1, int(r.get("INTERVAL", "1")))
    count = int(r["COUNT"]) if "COUNT" in r else None
    until = until_limit
    if "UNTIL" in r:
        u = parse_dt({}, r["UNTIL"]) or datetime.strptime(r["UNTIL"][:8], "%Y%m%d").replace(
            hour=23, minute=59, tzinfo=start.tzinfo)
        until = min(until, u)
    if freq not in ("DAILY", "WEEKLY"):
        return [start]  # shortcut: MONTHLY/YEARLY repeats show only the first date; add them if you need them
    out: List[datetime] = []
    if freq == "DAILY":
        steps = (start + timedelta(days=k * interval) for k in range(100000))
    else:
        days = sorted({DAYS.index(d[-2:]) for d in r.get("BYDAY", DAYS[start.weekday()]).split(",") if d[-2:] in DAYS})
        week0 = start - timedelta(days=start.weekday())
        steps = (week0 + timedelta(days=wk * 7 * interval + d) for wk in range(100000) for d in days)
    for t in steps:  # adding days to a zoned time keeps the wall clock, across DST changes too
        if t < start:
            continue
        if t > until or (count is not None and len(out) >= count):
            break
        out.append(t)
    return out


Meeting = Tuple[datetime, datetime, str]


def meetings(events: List[Props], now: datetime) -> List[Meeting]:
    """Timed meetings that end after now and start within the lookahead, soonest first."""
    limit = now + LOOKAHEAD
    overrides: Dict[Tuple[str, float], Props] = {}
    for ev in events:
        rid = first(ev, "RECURRENCE-ID")
        if rid:
            t = parse_dt(*rid)
            if t:
                overrides[((first(ev, "UID") or ({}, ""))[1], t.timestamp())] = ev
    out: List[Meeting] = []

    def add(ev: Props, start: datetime, length: timedelta) -> None:
        status = (first(ev, "STATUS") or ({}, ""))[1].upper()
        if status != "CANCELLED" and start + length > now and start < limit:
            out.append((start, start + length, unescape((first(ev, "SUMMARY") or ({}, "(no title)"))[1])))

    for ev in events:
        if "RECURRENCE-ID" in ev or "DTSTART" not in ev:
            continue
        start = parse_dt(*ev["DTSTART"][0])
        if start is None:
            continue  # all-day event
        end_prop, dur = first(ev, "DTEND"), first(ev, "DURATION")
        end = parse_dt(*end_prop) if end_prop else None
        length = end - start if end else (parse_duration(dur[1]) if dur else timedelta(0))
        uid = (first(ev, "UID") or ({}, ""))[1]
        excluded = set()
        for params, value in ev.get("EXDATE", []):
            for v in value.split(","):
                t = parse_dt(params, v)
                if t:
                    excluded.add(t.timestamp())
        rule = first(ev, "RRULE")
        for t in repeats(start, rule[1], limit) if rule else [start]:
            if t.timestamp() not in excluded and (uid, t.timestamp()) not in overrides:
                add(ev, t, length)
    for ev in overrides.values():  # moved or edited instances, at their own times
        s = parse_dt(*ev["DTSTART"][0]) if "DTSTART" in ev else None
        if s:
            e = parse_dt(*ev["DTEND"][0]) if "DTEND" in ev else None
            add(ev, s, (e - s) if e else timedelta(0))
    return sorted(out)


def view(items: List[Meeting], now: datetime) -> Tuple[str, Optional[Meeting]]:
    if not items:
        return "none", None
    start, end, title = items[0]
    if start <= now:
        return "now", items[0]
    left = (start - now).total_seconds()
    return ("urgent" if left <= 300 else "soon" if left < 3600 else "later"), items[0]


def center_band(ops: List[Dict[str, Any]], h: int) -> List[Dict[str, Any]]:
    """Move a layout made for a 16-row display to the vertical middle of a taller one."""
    top = max(0, (h - 16) // 2)
    for op in ops:
        if "y" in op:
            op["y"] += top
        if "clip" in op:
            op["clip"][1] += top
    return ops


def build_ops(mode: str, m: Optional[Meeting], now: datetime, w: int) -> List[Dict[str, Any]]:
    if m is None:
        return [{"op": "clear"},
                {"op": "icon", "name": "clock", "x": 2, "y": 4, "color": "#4a5260"},
                {"op": "text", "x": 12, "y": 4, "text": "NO MEETINGS", "font": "3x5", "color": "#9aa4b0"}]
    start, end, title = m
    color = {"now": "#22ee88", "urgent": "#ff4433", "soon": "#ffb000"}.get(mode, "#c8d0dc")
    text = title.upper()
    long = len(text) * 4 > w - 13  # 3x5 glyphs are 4 px apart
    title_op = {"op": "text", "x": 12, "y": 1, "text": text, "font": "3x5", "color": "#c8d0dc",
                "clip": [12, 1, w - 13, 5], **({"scroll": True, "speed": 16} if long else {})}
    ops: List[Dict[str, Any]] = [{"op": "clear"}, {"op": "icon", "name": "clock", "x": 2, "y": 4, "color": color}]
    if mode == "later":
        local = start.astimezone()
        when = f"AT {local:%H:%M}" if local.date() == now.date() else local.strftime("%a %H:%M").upper()
        ops.append({"op": "text", "x": 12, "y": 8, "text": when, "color": color})
    else:
        target = end if mode == "now" else start
        ops.append({"op": "countdown", "x": 12, "y": 8, "seconds": max(1, round((target - now).total_seconds())),
                    "color": color, "done_text": "NOW" if mode != "now" else "OVER",
                    **({} if mode == "now" else {"sound": "chime"})})
    ops.append(title_op)  # last: a scrolling text op must be the last op in a batch
    return ops


def main() -> int:
    parser = argparse.ArgumentParser(description="Show your next meeting from an .ics calendar on markee")
    parser.add_argument("--ics", required=True, help="Path or URL (https:// or webcal://) of an iCalendar feed")
    parser.add_argument("--refresh", type=float, default=300.0, help="Seconds between calendar reloads (default: 300)")
    parser.add_argument("--mute", action="store_true", help="No sounds")
    parser.add_argument("--url", default=default_url(), help="markee base URL")
    parser.add_argument("--token", default=os.environ.get("MARKEE_TOKEN"), help="Optional markee Bearer token")
    args = parser.parse_args()

    client = MarkeeClient(args.url, args.token)
    try:
        w, h = client.display_size()
    except (urllib.error.URLError, OSError, ValueError) as exc:
        print(f"Error: cannot reach markee at {args.url} ({exc})", file=sys.stderr)
        return 1

    events: Optional[List[Props]] = None
    loaded = 0.0
    last_key: Any = None
    warned: set = set()
    try:
        while True:
            if events is None or time.monotonic() - loaded >= max(30.0, args.refresh):
                try:
                    events = parse_events(read_ics(args.ics))
                    loaded = time.monotonic()
                except (OSError, urllib.error.URLError, ValueError) as exc:
                    print(f"cannot read {args.ics}: {exc}", file=sys.stderr)
                    if events is None:
                        return 1
                    loaded = time.monotonic()  # keep the old copy; try again after --refresh
            now = datetime.now().astimezone()
            mode, m = view(meetings(events, now), now)
            key = (mode, m)
            try:
                if key != last_key:
                    ops = center_band(build_ops(mode, m, now, w), h)
                    if args.mute:
                        ops = [{k: v for k, v in op.items() if k != "sound"} for op in ops]
                    client.draw(ops, transition="fade")
                    last_key = key
                    print(f"{mode:6} {m[0]:%a %H:%M} {m[2]}" if m else "no meetings")
                if m and mode in ("soon", "urgent") and (m[0] - now).total_seconds() <= 120 and m not in warned:
                    warned.add(m)
                    client.notify("IN 2 MIN", "#ffb000", None if args.mute else "bell")
            except (urllib.error.URLError, OSError) as exc:
                print(f"markee request failed: {exc}", file=sys.stderr)
            time.sleep(5)
    except KeyboardInterrupt:
        print("\nStopped.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
