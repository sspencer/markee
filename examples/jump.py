#!/usr/bin/env python3
"""
A one-button runner game for markee.

Your runner keeps moving; press Space or Enter in the markee window, tap the
bezel, or click the display to jump over the pillars. Each pillar you clear
scores a point, and the game speeds up as you go. Hit one and it's over:
press again to play another round.

Shows how to build an interactive app on markee: the game draws with POST
/draw at 30 frames per second over one keep-alive connection, and a second
thread long-polls GET /events for button presses and clicks.

Zero external Python dependencies (stdlib only).

Usage:
  python3 examples/jump.py
  python3 examples/jump.py --mute
"""

import argparse
import json
import os
import sys
import time
import urllib.error
import urllib.request
import http.client
import random
import threading
import urllib.parse
from typing import Any, Dict, List, Optional, Tuple

FPS = 30
GRAVITY = 90.0      # pixels per second squared
JUMP = 35.0         # take-off speed in pixels per second: about 6.8 pixels high
START_SPEED, MAX_SPEED = 30.0, 70.0
PLAYER_X, PLAYER_W, PLAYER_H = 8, 3, 4
GAME_OVER_TUNE = "E5:90,C5:90,A4:90,F4:300"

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


class Connection:
    """One keep-alive HTTP connection, so 30 draws a second don't each open a socket."""

    def __init__(self, base_url: str, token: Optional[str]):
        u = urllib.parse.urlsplit(base_url)
        self.conn = http.client.HTTPConnection(u.hostname or "127.0.0.1", u.port or 80, timeout=5)
        self.headers = {"Content-Type": "application/json"}
        if token:
            self.headers["Authorization"] = f"Bearer {token}"

    def draw(self, ops: List[Dict[str, Any]]) -> None:
        self.conn.request("POST", "/draw", json.dumps(ops), self.headers)
        resp = self.conn.getresponse()
        body = resp.read()
        if resp.status >= 400:
            raise OSError(f"HTTP {resp.status}: {body[:200]!r}")


def watch_presses(client: MarkeeClient, pressed: threading.Event, stop: threading.Event) -> None:
    """Long-poll /events and set pressed on every button press or click."""
    since = int(client.request("/events?since=0").get("last_id", 0))  # skip events from before the game
    while not stop.is_set():
        try:
            reply = client.request(f"/events?since={since}&wait=5000", timeout=10)
        except (urllib.error.URLError, OSError, ValueError):
            time.sleep(1)
            continue
        since = int(reply.get("last_id", since))
        if any(e.get("type") in ("button", "click") and e.get("detail") != "countdown_done"
               for e in reply.get("events", [])):
            pressed.set()


class Game:
    def __init__(self, w: int, h: int):
        self.w, self.h = w, h
        self.ground = h - 2  # top row of the ground
        self.best = 0
        self.reset()
        self.state = "ready"

    def reset(self) -> None:
        self.y = float(self.ground - PLAYER_H)  # top of the runner
        self.vy = 0.0
        self.speed = START_SPEED
        self.score = 0
        self.pillars: List[List[float]] = []  # [x, width, height, counted]
        self.next_gap = self.w * 0.6

    def press(self) -> None:
        if self.state == "play":
            if self.y >= self.ground - PLAYER_H:  # only from the ground
                self.vy = -JUMP
        elif self.state == "ready" or (self.state == "over" and time.monotonic() - self.over_at > 0.8):
            self.reset()
            self.state = "play"

    def step(self, dt: float) -> bool:
        """Advance one frame; returns True on the frame the runner crashes."""
        if self.state != "play":
            return False
        self.vy += GRAVITY * dt
        self.y = min(self.y + self.vy * dt, float(self.ground - PLAYER_H))
        if self.y >= self.ground - PLAYER_H:
            self.vy = 0.0
        for p in self.pillars:
            p[0] -= self.speed * dt
            if not p[3] and p[0] + p[1] < PLAYER_X:
                p[3] = 1
                self.score += 1
                self.speed = min(MAX_SPEED, START_SPEED + 2 * self.score)
        self.pillars = [p for p in self.pillars if p[0] + p[1] > 0]
        last = self.pillars[-1][0] if self.pillars else -1e9
        if self.w - last >= self.next_gap:
            self.pillars.append([float(self.w), random.randint(2, 3), random.randint(2, 5), 0])
            airtime = 2 * JUMP / GRAVITY
            # Room to land and take off again, plus some randomness.
            self.next_gap = random.uniform(max(16.0, self.speed * airtime * 0.9), self.speed * airtime * 1.8 + 12)
        top, bottom = self.y, self.y + PLAYER_H
        for x, pw, ph, _ in self.pillars:
            if x < PLAYER_X + PLAYER_W and x + pw > PLAYER_X and bottom > self.ground - ph and top < self.ground:
                self.state = "over"
                self.over_at = time.monotonic()
                self.best = max(self.best, self.score)
                return True
        return False

    def ops(self) -> List[Dict[str, Any]]:
        w, h = self.w, self.h
        ops: List[Dict[str, Any]] = [
            {"op": "clear"},
            {"op": "rect", "x": 0, "y": self.ground, "w": w, "h": h - self.ground, "fill": "#3a4a5a"},
        ]
        for x, pw, ph, _ in self.pillars:
            ops.append({"op": "rect", "x": round(x), "y": self.ground - int(ph), "w": int(pw), "h": int(ph),
                        "fill": "#22ee88"})
        runner = "#ff4433" if self.state == "over" else "#ffb000"
        ops.append({"op": "rect", "x": PLAYER_X, "y": round(self.y), "w": PLAYER_W, "h": PLAYER_H, "fill": runner})
        if self.state == "ready":
            ops.append({"op": "text", "y": 2, "text": "SPACE TO JUMP", "font": "3x5", "align": "center",
                        "color": "#c8d0dc"})
        elif self.state == "over":
            ops.append({"op": "rect", "x": 0, "y": 0, "w": w, "h": self.ground, "fill": "#000000", "alpha": 0.6})
            ops.append({"op": "text", "y": 0, "text": "GAME OVER", "align": "center", "color": "#ff4433"})
            ops.append({"op": "text", "y": 8, "text": f"{self.score} BEST {self.best}", "font": "3x5",
                        "align": "center", "color": "#c8d0dc"})
        else:
            ops.append({"op": "text", "x": w - 1, "y": 1, "text": str(self.score), "font": "3x5",
                        "align": "right", "color": "#ffffff"})
        return ops


def main() -> int:
    parser = argparse.ArgumentParser(description="One-button runner game for markee")
    parser.add_argument("--mute", action="store_true", help="No game-over tune")
    parser.add_argument("--url", default=default_url(), help="markee base URL")
    parser.add_argument("--token", default=os.environ.get("MARKEE_TOKEN"), help="Optional markee Bearer token")
    args = parser.parse_args()

    client = MarkeeClient(args.url, args.token)
    try:
        w, h = client.display_size()
    except (urllib.error.URLError, OSError, ValueError) as exc:
        print(f"Error: cannot reach markee at {args.url} ({exc})", file=sys.stderr)
        return 1

    pressed, stop = threading.Event(), threading.Event()
    threading.Thread(target=watch_presses, args=(client, pressed, stop), daemon=True).start()
    conn = Connection(args.url, args.token)
    game = Game(w, h)
    print("Press Space or Enter in the markee window, tap the bezel, or click the display to jump. Ctrl-C quits.")
    try:
        last = time.monotonic()
        while True:
            if pressed.is_set():
                pressed.clear()
                game.press()
            now = time.monotonic()
            crashed = game.step(min(now - last, 0.1))
            last = now
            conn.draw(game.ops())
            if crashed:
                print(f"Game over: {game.score} (best {game.best})")
                if not args.mute:
                    client.request("/alert", {"melody": GAME_OVER_TUNE})
            time.sleep(max(0.0, 1 / FPS - (time.monotonic() - now)))
    except KeyboardInterrupt:
        print("\nStopped.")
    except (OSError, http.client.HTTPException) as exc:
        print(f"markee request failed: {exc}", file=sys.stderr)
        return 1
    finally:
        stop.set()
        conn.conn.close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
