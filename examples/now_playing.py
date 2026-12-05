#!/usr/bin/env python3
"""
Now Playing panel applet for markee with on-screen transport controls.

Polls the active media player:
  - macOS: Spotify and Apple Music (via osascript)
  - Linux: Any MPRIS player (via playerctl)
  - Fallback/Demo: `--demo` or `--track "Title - Artist"`

Layout (72x16 shown; 20+ row matrices draw the second line in the larger font):

    +----------------------------------------------------+-----+
    | Track title (proportional font)                    | |>  |  play / pause
    |                                                    |     |
    | ARTIST - ALBUM (small font)                        | >|  |  next track
    |=========== progress bar (album-art color) ---------|     |
    +----------------------------------------------------+-----+

  - Two lines: the song title on top, "Artist - Album" underneath
  - Playback progress bar along the bottom, tinted with the vibrant highlight
    color sampled from the current track's album art (Apple Music artwork,
    Spotify artwork URL, MPRIS mpris:artUrl, or the iTunes Search API)
  - Clickable play/pause and next buttons on the right (GET /events clicks);
    Space/Enter or a bezel tap toggles play/pause; clicking a text line
    scrolls it once right away
  - Nothing scrolls continuously: text too long for its line sits still,
    left-aligned, and scrolls through once every 30 seconds (`--scroll-every`)

Zero external Python dependencies (stdlib only; uses built-in `sips` on macOS).

Usage:
  python3 examples/now_playing.py
  python3 examples/now_playing.py --demo
  python3 examples/now_playing.py --scroll-every 20 --speed 30
"""

import argparse
import colorsys
import json
import os
import platform
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import unicodedata
import urllib.error
import urllib.parse
import urllib.request
from dataclasses import dataclass
from typing import Any, Dict, List, Optional, Tuple


DEFAULT_ACCENT = "#1db954"


def default_url() -> str:
    if os.environ.get("MARKEE_URL"):
        return os.environ["MARKEE_URL"].rstrip("/")
    host = os.environ.get("MARKEE_HOST", "127.0.0.1")
    port = os.environ.get("MARKEE_PORT", "7433")
    return f"http://{host}:{port}"


def _run_cmd(args: List[str], timeout: float = 2.0) -> Optional[str]:
    try:
        res = subprocess.run(args, capture_output=True, text=True, timeout=timeout, check=False)
        if res.returncode == 0:
            return res.stdout.strip()
    except (OSError, subprocess.SubprocessError):
        pass
    return None


def _read_bmp_rgb(bmp_path: str) -> List[Tuple[int, int, int]]:
    """Parse an uncompressed 24-bit or 32-bit BMP into a list of (r, g, b) tuples."""
    with open(bmp_path, "rb") as f:
        data = f.read()
    if len(data) < 54 or data[:2] != b"BM":
        return []
    pix_off = struct.unpack_from("<I", data, 10)[0]
    w, h = struct.unpack_from("<ii", data, 18)
    bpp = struct.unpack_from("<H", data, 28)[0]
    comp = struct.unpack_from("<I", data, 30)[0]
    if w <= 0 or h == 0 or bpp not in (24, 32) or comp not in (0, 3):
        return []
    abs_h = abs(h)
    bytes_pp = bpp // 8
    row_stride = ((w * bytes_pp + 3) // 4) * 4
    pixels: List[Tuple[int, int, int]] = []
    for y in range(abs_h):
        off = pix_off + y * row_stride
        if off + w * bytes_pp > len(data):
            break
        for x in range(w):
            p = off + x * bytes_pp
            b, g, r = data[p], data[p + 1], data[p + 2]
            pixels.append((r, g, b))
    return pixels


def _image_file_to_rgb(img_path: str, tmp_dir: str) -> List[Tuple[int, int, int]]:
    """Convert any JPEG/PNG/TIFF artwork file into 24x24 RGB tuples using system tools."""
    bmp_path = os.path.join(tmp_dir, "thumb.bmp")
    if shutil.which("sips"):
        res = subprocess.run(
            ["sips", "-z", "24", "24", "-s", "format", "bmp", img_path, "--out", bmp_path],
            capture_output=True,
            timeout=3.0,
            check=False,
        )
        if res.returncode == 0 and os.path.exists(bmp_path):
            return _read_bmp_rgb(bmp_path)

    if shutil.which("convert"):
        res = subprocess.run(
            ["convert", img_path, "-resize", "24x24!", "BMP3:" + bmp_path],
            capture_output=True,
            timeout=3.0,
            check=False,
        )
        if res.returncode == 0 and os.path.exists(bmp_path):
            return _read_bmp_rgb(bmp_path)

    if shutil.which("ffmpeg"):
        res = subprocess.run(
            ["ffmpeg", "-y", "-loglevel", "error", "-i", img_path, "-vf", "scale=24:24", bmp_path],
            capture_output=True,
            timeout=3.0,
            check=False,
        )
        if res.returncode == 0 and os.path.exists(bmp_path):
            return _read_bmp_rgb(bmp_path)

    return []


def extract_highlight_color(pixels: List[Tuple[int, int, int]]) -> Optional[str]:
    """
    Pick a vivid, Tesla-style ambient highlight color from sampled RGB pixels.

    Buckets chromatic pixels across 36 hue slices (10 deg each), weighting by
    saturation and luminance so luminous accent colors beat dark shadows and
    muddy grays, then boosts brightness/saturation for crisp LED readability.
    """
    if not pixels:
        return None

    buckets: List[List[Tuple[float, int, int, int]]] = [[] for _ in range(36)]
    for r, g, b in pixels:
        h, s, v = colorsys.rgb_to_hsv(r / 255.0, g / 255.0, b / 255.0)
        if s < 0.15 or v < 0.15:
            continue
        if s < 0.18 and v > 0.88:
            continue
        # Favor rich, luminous mid-to-bright accents over muddy shadows
        weight = (s ** 1.6) * (v ** 0.8) * (1.0 - abs(v - 0.65) * 0.35)
        buckets[int(h * 36) % 36].append((weight, r, g, b))

    totals = [sum(item[0] for item in bkt) for bkt in buckets]
    best_idx = max(range(36), key=lambda i: totals[i])

    if totals[best_idx] <= 0.0:
        # Monochrome / grayscale album cover: return a clean cool-silver highlight
        avg_luma = sum(0.2126 * r + 0.7152 * g + 0.0722 * b for r, g, b in pixels) / len(pixels)
        return "#e8edf5" if avg_luma >= 90 else "#8aa0b8"

    # Blend winning bucket with immediate neighbors for smooth hue accuracy
    pts = buckets[best_idx] + buckets[(best_idx - 1) % 36] + buckets[(best_idx + 1) % 36]
    tw = sum(item[0] for item in pts)
    rr = sum(item[0] * item[1] for item in pts) / tw
    gg = sum(item[0] * item[2] for item in pts) / tw
    bb = sum(item[0] * item[3] for item in pts) / tw

    h, s, v = colorsys.rgb_to_hsv(rr / 255.0, gg / 255.0, bb / 255.0)
    nr, ng, nb = colorsys.hsv_to_rgb(h, max(s, 0.60), max(v, 0.85))
    return f"#{int(round(nr * 255)):02x}{int(round(ng * 255)):02x}{int(round(nb * 255)):02x}"


def _download_to_file(url: str, dst_path: str, timeout: float = 3.5) -> bool:
    try:
        if url.startswith("file://"):
            local = urllib.parse.unquote(urllib.parse.urlparse(url).path)
            if os.path.isfile(local):
                shutil.copyfile(local, dst_path)
                return True
            return False
        if url.startswith("http://") or url.startswith("https://"):
            req = urllib.request.Request(url, headers={"User-Agent": "markee-now-playing"})
            with urllib.request.urlopen(req, timeout=timeout) as resp:
                data = resp.read(4 * 1024 * 1024)
            with open(dst_path, "wb") as f:
                f.write(data)
            return len(data) > 0
    except Exception:
        pass
    return False


def _fetch_itunes_artwork_url(track: str, artist: str) -> Optional[str]:
    term = f"{artist} {track}".strip()
    if not term:
        return None
    try:
        q = urllib.parse.urlencode({"term": term, "entity": "song", "limit": "1"})
        req = urllib.request.Request(
            f"https://itunes.apple.com/search?{q}",
            headers={"User-Agent": "markee-now-playing"},
        )
        with urllib.request.urlopen(req, timeout=3.0) as resp:
            payload = json.loads(resp.read().decode("utf-8", errors="replace"))
        results = payload.get("results") or []
        if results and results[0].get("artworkUrl100"):
            return str(results[0]["artworkUrl100"])
    except Exception:
        pass
    return None


def _extract_apple_music_artwork(dst_path: str) -> bool:
    escaped = dst_path.replace("\\", "\\\\").replace('"', '\\"')
    script = (
        'tell application "Music"\n'
        '  if (count of artworks of current track) > 0 then\n'
        '    set rawData to raw data of artwork 1 of current track\n'
        f'    set fRef to open for access (POSIX file "{escaped}") with write permission\n'
        '    try\n'
        '      set eof fRef to 0\n'
        '      write rawData to fRef\n'
        '      close access fRef\n'
        '      return "OK"\n'
        '    on error\n'
        '      try\n'
        '        close access fRef\n'
        '      end try\n'
        '    end try\n'
        '  end if\n'
        'end tell\n'
        'return ""'
    )
    out = _run_cmd(["osascript", "-e", script], timeout=3.0)
    return out == "OK" and os.path.isfile(dst_path) and os.path.getsize(dst_path) > 0


def resolve_album_highlight(
    app: str,
    track: str,
    artist: str,
    art_url: str,
) -> Optional[str]:
    """Retrieve album art for the current track and return its highlight hex color."""
    try:
        with tempfile.TemporaryDirectory(prefix="markee-art-") as td:
            img_path = os.path.join(td, "cover.img")
            have_art = False

            if app == "Music" and platform.system() == "Darwin":
                have_art = _extract_apple_music_artwork(img_path)

            if not have_art and art_url:
                have_art = _download_to_file(art_url, img_path)

            if not have_art and (track or artist):
                fallback_url = _fetch_itunes_artwork_url(track, artist)
                if fallback_url:
                    have_art = _download_to_file(fallback_url, img_path)

            if not have_art:
                return None

            pixels = _image_file_to_rgb(img_path, td)
            return extract_highlight_color(pixels)
    except Exception:
        return None



# --------------------------------------------------------------------------
# Media players
# --------------------------------------------------------------------------

@dataclass(frozen=True)
class Track:
    state: str = "idle"  # "playing", "paused" or "idle"
    app: str = ""
    title: str = ""
    artist: str = ""
    album: str = ""
    art_url: str = ""
    position: Optional[float] = None  # seconds into the track when polled
    duration: Optional[float] = None  # seconds
    polled_at: float = 0.0  # time.monotonic() of the poll

    @property
    def identity(self) -> Tuple[str, str, str, str]:
        return (self.app, self.title, self.artist, self.album)

    def position_at(self, now: float) -> Optional[float]:
        if self.position is None:
            return None
        pos = self.position + (now - self.polled_at if self.state == "playing" else 0.0)
        if self.duration:
            pos = min(pos, self.duration)
        return max(0.0, pos)


IDLE = Track()


def _to_float(text: str) -> Optional[float]:
    # AppleScript reals use the locale's decimal separator (e.g. "12,5").
    try:
        return float(text.strip().replace(",", "."))
    except ValueError:
        return None


def poll_macos() -> Track:
    for app in ("Spotify", "Music"):
        extra = (
            '      try\n        set artUrl to (artwork url of current track) as text\n      end try\n'
            if app == "Spotify"
            else ''
        )
        script = (
            f'if application "{app}" is running then\n'
            f'  tell application "{app}"\n'
            f'    set pstate to (player state as text)\n'
            f'    if pstate is "playing" or pstate is "paused" then\n'
            f'      set tname to ""\n'
            f'      set tartist to ""\n'
            f'      set talbum to ""\n'
            f'      set artUrl to ""\n'
            f'      set tpos to ""\n'
            f'      set tdur to ""\n'
            f'      try\n        set tname to (name of current track) as text\n      end try\n'
            f'      try\n        set tartist to (artist of current track) as text\n      end try\n'
            f'      try\n        set talbum to (album of current track) as text\n      end try\n'
            f'      try\n        set tpos to (player position) as text\n      end try\n'
            f'      try\n        set tdur to (duration of current track) as text\n      end try\n'
            f'{extra}'
            f'      return pstate & "|||" & tname & "|||" & tartist & "|||" & talbum'
            f' & "|||" & artUrl & "|||" & tpos & "|||" & tdur\n'
            f'    end if\n'
            f'  end tell\n'
            f'end if\n'
            f'return ""'
        )
        out = _run_cmd(["osascript", "-e", script])
        if not out or "|||" not in out:
            continue
        parts = (out.split("|||") + [""] * 7)[:7]
        state, title, artist, album, art_url, pos_s, dur_s = (p.strip() for p in parts)
        if not title:
            continue
        duration = _to_float(dur_s)
        if duration is not None and app == "Spotify":
            duration /= 1000.0  # Spotify reports milliseconds; Music reports seconds
        return Track(
            state=state.lower(), app=app, title=title, artist=artist, album=album,
            art_url=art_url, position=_to_float(pos_s), duration=duration or None,
            polled_at=time.monotonic(),
        )
    return IDLE


def poll_linux() -> Track:
    if not shutil.which("playerctl"):
        return IDLE
    status = (_run_cmd(["playerctl", "status"]) or "").lower()
    if status not in ("playing", "paused"):
        return IDLE
    fmt = "{{title}}|||{{artist}}|||{{album}}|||{{mpris:artUrl}}|||{{position}}|||{{mpris:length}}"
    meta = _run_cmd(["playerctl", "metadata", "--format", fmt])
    if not meta or "|||" not in meta:
        return IDLE
    parts = (meta.split("|||") + [""] * 6)[:6]
    title, artist, album, art_url, pos_us, len_us = (p.strip() for p in parts)
    if not title:
        return IDLE
    pos = _to_float(pos_us)
    length = _to_float(len_us)
    return Track(
        state=status, app="mpris", title=title, artist=artist, album=album, art_url=art_url,
        position=pos / 1e6 if pos is not None else None,
        duration=length / 1e6 if length else None,
        polled_at=time.monotonic(),
    )


class SystemPlayer:
    """The real media player: Spotify / Apple Music on macOS, MPRIS on Linux."""

    def __init__(self) -> None:
        self.app = ""

    def poll(self) -> Track:
        track = poll_macos() if platform.system() == "Darwin" else poll_linux()
        if track.app:
            self.app = track.app
        return track

    def control(self, action: str) -> bool:
        if platform.system() == "Darwin":
            if not self.app:
                return False
            verb = "playpause" if action == "playpause" else "next track"
            return _run_cmd(["osascript", "-e", f'tell application "{self.app}" to {verb}']) is not None
        if shutil.which("playerctl"):
            return _run_cmd(["playerctl", "play-pause" if action == "playpause" else "next"]) is not None
        return False


DEMO_TRACKS = [
    # (title, artist, album, duration seconds, album-art accent)
    ("Midnight City", "M83", "Hurry Up, We're Dreaming", 244, "#e03cff"),
    ("Instant Crush (feat. Julian Casablancas)", "Daft Punk", "Random Access Memories", 337, "#ff9d2e"),
    ("Resonance", "HOME", "Odyssey", 212, "#24e0d0"),
]


class DemoPlayer:
    """Simulated player that keeps time and obeys the on-screen buttons."""

    def __init__(self) -> None:
        self.index = 0
        self.playing = True
        self.position = 0.0
        self.mark = time.monotonic()

    def _advance(self) -> None:
        now = time.monotonic()
        if self.playing:
            self.position += now - self.mark
        self.mark = now
        while self.position >= DEMO_TRACKS[self.index][3]:
            self.position -= DEMO_TRACKS[self.index][3]
            self.index = (self.index + 1) % len(DEMO_TRACKS)

    def accent(self) -> str:
        return DEMO_TRACKS[self.index][4]

    def poll(self) -> Track:
        self._advance()
        title, artist, album, duration, _ = DEMO_TRACKS[self.index]
        return Track(
            state="playing" if self.playing else "paused", app="demo", title=title, artist=artist,
            album=album, position=self.position, duration=float(duration), polled_at=self.mark,
        )

    def control(self, action: str) -> bool:
        self._advance()
        if action == "playpause":
            self.playing = not self.playing
        else:
            self.index = (self.index + 1) % len(DEMO_TRACKS)
            self.position = 0.0
        return True


class FixedTrack:
    """`--track "Title - Artist"`: a static label with no playback control."""

    def __init__(self, label: str) -> None:
        title, sep, artist = label.partition(" - ")
        self.track = Track(state="playing", app="fixed", title=title.strip(),
                           artist=artist.strip() if sep else "")

    def poll(self) -> Track:
        return self.track

    def control(self, action: str) -> bool:
        return False


# --------------------------------------------------------------------------
# Text measurement (mirrors markee's built-in fonts)
# --------------------------------------------------------------------------

# Glyph widths of the proportional font for '!'..'~' (0x21..0x7E); a space is 3 px
# and every glyph but the last is followed by a 1 px gap.
_PROP_WIDTHS = "1355552335525255355555555224545555555555355555555555555555353553555555553443555555555555553135"
_FONT_HEIGHT = {"prop": 9, "small": 5}  # prop: 7 px caps + 2 px descenders
_PUNCT = str.maketrans({
    "‘": "'", "’": "'", "“": '"', "”": '"', "–": "-", "—": "-",
    "…": "...", "·": "-", "•": "-", "×": "x", " ": " ",
})


def to_ascii(text: str) -> str:
    """markee fonts cover printable ASCII only: fold accents and smart punctuation."""
    text = unicodedata.normalize("NFKD", text.translate(_PUNCT))
    text = "".join(ch for ch in text if 0x20 <= ord(ch) <= 0x7E)
    return " ".join(text.split())[:240]  # scrolling text is capped at 511 bytes


def text_width(text: str, font: str) -> int:
    if font == "small":
        return len(text) * 4
    width = 0
    for i, ch in enumerate(text):
        if ch == " ":
            width += 3
        else:
            width += int(_PROP_WIDTHS[ord(ch) - 0x21]) + (1 if i + 1 < len(text) else 0)
    return width


# --------------------------------------------------------------------------
# Layout and rendering
# --------------------------------------------------------------------------

# Always two lines: the title, then "Artist - Album". The second line uses the
# proportional font when there is room (20+ rows) and the small font otherwise;
# matrices under 16 rows fall back to the title alone.
LINE_PLANS: List[List[Tuple[str, str]]] = [
    [("title", "prop"), ("artist_album", "prop")],
    [("title", "prop"), ("artist_album", "small")],
    [("title", "prop")],
    [("title", "small")],
]

BG = "#05070c"
BUTTON = 7  # glyph height; button boxes are BUTTON+2 wide


@dataclass
class Line:
    field: str
    font: str
    y: int
    text: str = ""
    width: int = 0


class Layout:
    def __init__(self, size: Tuple[int, int]) -> None:
        self.w, self.h = size
        for plan in LINE_PLANS:
            lines_h = sum(_FONT_HEIGHT[f] for _, f in plan) + len(plan) - 1
            if lines_h + 1 <= self.h or plan is LINE_PLANS[-1]:
                break
        self.lines_h = lines_h
        self.top = max(0, (self.h - 1 - lines_h) // 2)
        self.plan = plan

        # Transport buttons: stacked in a 9 px column when there is room, else side by side.
        box_w = BUTTON + 2
        if lines_h >= 2 * BUTTON + 1:
            self.col_x = self.w - box_w
            self.buttons = {
                "playpause": (self.col_x, self.top),
                "next": (self.col_x, self.top + lines_h - BUTTON),
            }
        else:
            self.col_x = self.w - 2 * box_w
            by = self.top + max(0, (min(lines_h, 9) - BUTTON) // 2)
            self.buttons = {"playpause": (self.col_x, by), "next": (self.col_x + box_w, by)}
        self.box_w = box_w
        self.clip_x = 0
        self.clip_w = max(1, self.col_x - 2)

    def lines_for(self, track: Track) -> List[Line]:
        lines: List[Line] = []
        y = self.top
        for field, font in self.plan:
            if field == "artist_album":
                text = " - ".join(p for p in (track.artist, track.album) if p)
            else:
                text = getattr(track, field)
            text = to_ascii(text)
            if font == "small":
                text = text.upper()
            lines.append(Line(field, font, y, text, text_width(text, font)))
            y += _FONT_HEIGHT[font] + 1
        return lines

    def overflows(self, line: Line) -> bool:
        return line.width > self.clip_w

    def scroll_seconds(self, line: Line, speed: float) -> float:
        return (self.clip_w + line.width) / speed

    def hit(self, x: int, y: int, lines: List[Line]) -> Optional[str]:
        """Map a click to "playpause", "next", "line:<index>" or None."""
        for action, (bx, by) in self.buttons.items():
            if bx - 1 <= x < bx + self.box_w and by - 1 <= y <= by + BUTTON:
                return action
        if x >= self.col_x - 1:  # the button column: pick whichever is closer
            pp, nx = self.buttons["playpause"], self.buttons["next"]
            if pp[0] == nx[0]:
                return "playpause" if abs(y - pp[1] - 3) <= abs(y - nx[1] - 3) else "next"
            return "playpause" if x < nx[0] else "next"
        for i, line in enumerate(lines):
            if line.y - 1 <= y <= line.y + _FONT_HEIGHT[line.font]:
                return f"line:{i}"
        return None


def _button_ops(layout: Layout, playing: bool, accent: str, controllable: bool) -> List[Dict[str, Any]]:
    ops: List[Dict[str, Any]] = []
    for action, (bx, by) in layout.buttons.items():
        ops.append({"op": "rect", "x": bx, "y": by, "w": layout.box_w, "h": BUTTON,
                    "fill": "#121822", "color": "none", "radius": 1})
        gx = bx + 1
        if not controllable:
            color = "#3a4250"
        elif action == "playpause":
            color = accent if playing else "amber"
        else:
            color = "#aab4c2"
        if action == "playpause" and playing:  # pause: two bars
            ops.append({"op": "rect", "x": gx + 1, "y": by, "w": 2, "h": BUTTON, "fill": color, "color": "none"})
            ops.append({"op": "rect", "x": gx + 4, "y": by, "w": 2, "h": BUTTON, "fill": color, "color": "none"})
        elif action == "playpause":  # play: triangle
            ops += _triangle_ops(gx + 2, by, color)
        else:  # next: triangle + bar
            ops += _triangle_ops(gx, by, color)
            ops.append({"op": "rect", "x": gx + 5, "y": by, "w": 2, "h": BUTTON, "fill": color, "color": "none"})
    return ops


def _triangle_ops(x: int, y: int, color: str) -> List[Dict[str, Any]]:
    """A crisp 4x7 right-pointing triangle, one pixel span per row."""
    return [{"op": "line", "x1": x, "y1": y + row, "x2": x + span - 1, "y2": y + row, "color": color}
            for row, span in enumerate((1, 2, 3, 4, 3, 2, 1))]


def build_ops(
    layout: Layout,
    track: Track,
    lines: List[Line],
    progress: Optional[float],
    accent: Optional[str],
    title_color: str,
    controllable: bool,
    scroll_line: Optional[int] = None,
    speed: float = 24.0,
    button_color: Optional[str] = None,
) -> List[Dict[str, Any]]:
    w, h = layout.w, layout.h
    if track.state == "idle" or not track.title:
        return [
            {"op": "clear"},
            {"op": "icon", "name": "music", "x": 3, "y": max(0, (h - 8) // 2), "color": "#445566"},
            {"op": "text", "x": 14, "y": max(0, (h - 7) // 2), "text": "NO MUSIC", "color": "#556677", "font": "prop"},
        ]

    playing = track.state == "playing"
    accent_color = accent or DEFAULT_ACCENT
    ops: List[Dict[str, Any]] = [{"op": "clear", "color": BG}]
    ops += _button_ops(layout, playing, button_color or accent_color, controllable)

    # Progress bar along the bottom of the text area, in the album-art highlight color.
    bar_x1 = layout.clip_x + layout.clip_w - 1
    if accent:
        ops.append({"op": "line", "x1": layout.clip_x, "y1": h - 1, "x2": bar_x1, "y2": h - 1,
                    "color": accent, "alpha": 0.22 if playing else 0.12})
        if progress is not None:
            filled = int(round(progress * (bar_x1 - layout.clip_x + 1)))
            if filled > 0:
                ops.append({"op": "line", "x1": layout.clip_x, "y1": h - 1,
                            "x2": layout.clip_x + filled - 1, "y2": h - 1,
                            "color": accent, "alpha": 1.0 if playing else 0.5})

    colors = [title_color if playing else "#9aa5b1", "#8b95a5", "#6c7686"]
    text_ops: List[Dict[str, Any]] = []
    scroll_op: Optional[Dict[str, Any]] = None
    for i, line in enumerate(lines):
        if not line.text:
            continue
        op: Dict[str, Any] = {
            "op": "text", "x": layout.clip_x, "y": line.y, "text": line.text,
            "color": colors[min(i, len(colors) - 1)], "font": line.font,
            "clip": [layout.clip_x, line.y, layout.clip_w, _FONT_HEIGHT[line.font]],
        }
        if i == scroll_line:
            # One pass: glide left from the resting position, come back in from the right, stop.
            op["scroll"] = 1
            op["speed"] = speed
            scroll_op = op
            continue
        text_ops.append(op)
        if layout.overflows(line):
            # Fade the cut-off edge so a truncated line reads as "more to come".
            right = layout.clip_x + layout.clip_w - 1
            for dx, alpha in ((0, 0.8), (1, 0.5), (2, 0.25)):
                text_ops.append({"op": "line", "x1": right - dx, "y1": line.y, "x2": right - dx,
                                 "y2": line.y + _FONT_HEIGHT[line.font] - 1, "color": BG, "alpha": alpha})
    # The scrolling op must come last: later ops would be painted over by the scroller.
    if scroll_op:
        text_ops.append(scroll_op)
    return ops + text_ops


# --------------------------------------------------------------------------
# markee client
# --------------------------------------------------------------------------

class Markee:
    def __init__(self, base_url: str, token: Optional[str]) -> None:
        self.base_url = base_url.rstrip("/")
        self.token = token

    def _req(self, method: str, path: str, payload: Any = None, timeout: float = 5.0) -> Any:
        headers = {"Content-Type": "application/json"}
        if self.token:
            headers["Authorization"] = f"Bearer {self.token}"
        data = json.dumps(payload).encode("utf-8") if payload is not None else None
        req = urllib.request.Request(f"{self.base_url}{path}", data=data, headers=headers, method=method)
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            body = resp.read()
        return json.loads(body.decode("utf-8")) if body else None

    def size(self) -> Tuple[int, int]:
        info = self._req("GET", "/info")
        return int(info.get("width", 72)), int(info.get("height", 16))

    def draw(self, ops: List[Dict[str, Any]], transition: Optional[str] = None) -> None:
        self._req("POST", f"/draw?transition={transition}" if transition else "/draw", ops)

    def events(self, since: int, wait_s: float) -> Dict[str, Any]:
        wait_ms = max(0, min(5000, int(wait_s * 1000)))
        return self._req("GET", f"/events?since={since}&wait={wait_ms}", timeout=wait_s + 5.0)


# --------------------------------------------------------------------------
# Main loop
# --------------------------------------------------------------------------

class ScrollScheduler:
    """Scrolls each overflowing line once every `every` seconds, one line at a time."""

    def __init__(self, every: float, first_delay: float = 3.0) -> None:
        self.every = every
        self.first_delay = first_delay
        self.next_at: Dict[int, float] = {}
        self.busy_until = 0.0

    def reset(self, overflowing: List[int], now: float) -> None:
        # Stagger the lines so they take turns instead of queuing back to back.
        step = self.every / max(1, len(overflowing))
        self.next_at = {i: now + self.first_delay + n * step for n, i in enumerate(overflowing)}
        self.busy_until = 0.0

    def scrolling(self, now: float) -> bool:
        return now < self.busy_until

    def due(self, now: float) -> Optional[int]:
        if self.scrolling(now):
            return None
        ready = [i for i, t in self.next_at.items() if t <= now]
        return min(ready, key=lambda i: self.next_at[i]) if ready else None

    def started(self, index: int, now: float, seconds: float) -> None:
        self.busy_until = now + seconds + 0.25
        self.next_at[index] = now + self.every
        # Never let another line start scrolling right as this one settles.
        for i, t in self.next_at.items():
            if i != index and t < self.busy_until + 1.0:
                self.next_at[i] = self.busy_until + 1.0

    def cancel(self) -> None:
        self.busy_until = 0.0


def main() -> int:
    parser = argparse.ArgumentParser(description="Now Playing LED panel with transport controls and album-art progress bar")
    parser.add_argument("--url", default=default_url(), help="markee base URL")
    parser.add_argument("--token", default=os.environ.get("MARKEE_TOKEN"), help="Optional Bearer token")
    parser.add_argument("--interval", type=float, default=2.0, help="Player poll interval in seconds (default: 2.0)")
    parser.add_argument("--speed", type=float, default=26.0, help="Scroll speed in px/s (default: 26)")
    parser.add_argument("--scroll-every", type=float, default=30.0,
                        help="Seconds between one-time scrolls of a line that is too long (default: 30; 0 never scrolls)")
    parser.add_argument("--color", default="warmwhite", help="Track title color (default: warmwhite)")
    parser.add_argument("--icon-color", help="Override play/pause button color (defaults to album art highlight color)")
    parser.add_argument("--accent-color", help="Override progress bar color instead of sampling album art")
    parser.add_argument("--no-accent", action="store_true", help="Disable the bottom album-art progress bar")
    parser.add_argument("--track", help='Display a fixed "Title - Artist" instead of polling a media player')
    parser.add_argument("--demo", action="store_true", help="Simulate a player with sample tracks (buttons work)")
    args = parser.parse_args()

    if args.speed <= 0 or args.speed > 1000:
        parser.error("--speed must be > 0 and <= 1000")

    client = Markee(args.url, args.token)
    try:
        size = client.size()
    except (urllib.error.URLError, OSError, ValueError) as exc:
        print(f"Error: cannot read display size from {args.url}/info ({exc})", file=sys.stderr)
        return 1

    player: Any = FixedTrack(args.track) if args.track else DemoPlayer() if args.demo else SystemPlayer()
    controllable = not args.track
    layout = Layout(size)
    scheduler = ScrollScheduler(args.scroll_every) if args.scroll_every > 0 else None

    try:
        last_event_id = int(client.events(0, 0.0).get("last_id", 0))
        events_ok = True
    except (urllib.error.URLError, OSError, ValueError):
        last_event_id, events_ok = 0, False
        print("Warning: GET /events unavailable; on-screen buttons disabled", file=sys.stderr)

    accent_cache: Dict[str, Optional[str]] = {}
    track = IDLE
    lines: List[Line] = []
    accent: Optional[str] = None
    next_poll = 0.0
    drawn_key: Optional[Tuple[Any, ...]] = None
    drawn_identity: Optional[Tuple[str, str, str, str]] = None
    drawn_bar: Optional[int] = None
    redraw_after_scroll = False
    quiet_until = 0.0  # let a fade transition finish before the next redraw

    print(f"Now Playing connected to {args.url} at {size[0]}x{size[1]} (Ctrl+C to stop)")

    def resolve_accent(t: Track) -> Optional[str]:
        if args.no_accent or t.state == "idle" or not t.title:
            return None
        if args.accent_color:
            return args.accent_color
        if isinstance(player, DemoPlayer):
            return player.accent()
        if isinstance(player, FixedTrack):
            return DEFAULT_ACCENT
        cache_key = f"{t.app}|{t.title}|{t.artist}|{t.art_url}"
        if cache_key not in accent_cache:
            accent_cache[cache_key] = resolve_album_highlight(t.app, t.title, t.artist, t.art_url) or DEFAULT_ACCENT
        return accent_cache[cache_key]

    def draw(scroll_line: Optional[int] = None, transition: Optional[str] = None) -> bool:
        now = time.monotonic()
        pos = track.position_at(now)
        progress = (pos / track.duration) if (pos is not None and track.duration) else None
        ops = build_ops(layout, track, lines, progress, accent, args.color, controllable,
                        scroll_line=scroll_line, speed=args.speed, button_color=args.icon_color)
        try:
            client.draw(ops, transition=transition)
            return True
        except (urllib.error.URLError, OSError) as exc:
            print(f"Warning: cannot reach markee ({getattr(exc, 'reason', exc)})", file=sys.stderr)
            return False

    def bar_pixels(now: float) -> Optional[int]:
        pos = track.position_at(now)
        if pos is None or not track.duration:
            return None
        return int(round(pos / track.duration * layout.clip_w))

    def handle_action(action: str) -> None:
        nonlocal next_poll
        if action.startswith("line:"):
            idx = int(action[5:])
            if scheduler and idx < len(lines) and layout.overflows(lines[idx]):
                scheduler.next_at[idx] = time.monotonic()
                scheduler.cancel()
            return
        if not controllable:
            return
        if player.control(action):
            print(f"> {action}")
            next_poll = time.monotonic() + (0.0 if isinstance(player, DemoPlayer) else 0.35)

    try:
        while True:
            now = time.monotonic()
            if now >= next_poll:
                track = player.poll()
                accent = resolve_accent(track)
                next_poll = time.monotonic() + max(0.5, args.interval)
                now = time.monotonic()

            key = (track.state, track.identity, accent)
            if key != drawn_key:
                identity_changed = track.identity != drawn_identity
                lines = layout.lines_for(track)
                transition = "fade" if (drawn_key is not None and identity_changed) else None
                if draw(transition=transition):
                    label = " - ".join(p for p in (track.title, track.artist, track.album) if p)
                    print(f"[{track.state}] {label or '(idle)'}" + (f" [accent {accent}]" if accent else ""))
                    drawn_key, drawn_identity = key, track.identity
                    drawn_bar = bar_pixels(now)
                    quiet_until = now + (0.6 if transition else 0.0)
                    if scheduler and (identity_changed or track.state == "idle"):
                        overflowing = [i for i, ln in enumerate(lines) if layout.overflows(ln)]
                        scheduler.reset(overflowing if track.state != "idle" else [], now)
                    elif scheduler:
                        scheduler.cancel()  # the redraw stopped any scroll in progress
            elif now >= quiet_until and (scheduler is None or not scheduler.scrolling(now)):
                due = scheduler.due(now) if scheduler else None
                if due is not None:
                    if draw(scroll_line=due):
                        scheduler.started(due, now, layout.scroll_seconds(lines[due], args.speed))
                        redraw_after_scroll = True
                elif (redraw_after_scroll or bar_pixels(now) != drawn_bar) and draw():
                    drawn_bar = bar_pixels(now)
                    redraw_after_scroll = False

            # Sleep by long-polling for clicks so the buttons respond immediately.
            wait_s = max(0.05, min(0.25, next_poll - time.monotonic()))
            if events_ok:
                try:
                    resp = client.events(last_event_id, wait_s)
                    last_event_id = int(resp.get("last_id", last_event_id))
                    for ev in resp.get("events", []):
                        if ev.get("type") == "click" and ev.get("detail", "left") == "left":
                            action = layout.hit(int(ev.get("x", -1)), int(ev.get("y", -1)), lines)
                        elif ev.get("type") == "button" and ev.get("detail") != "countdown_done":
                            action = "playpause"
                        else:
                            action = None
                        if action and track.state != "idle":
                            handle_action(action)
                except (urllib.error.URLError, OSError, ValueError):
                    time.sleep(wait_s)
            else:
                time.sleep(wait_s)
    except KeyboardInterrupt:
        print("\nStopped.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
