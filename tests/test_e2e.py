"""End-to-end tests against the compiled ./markee binary.

Spawns isolated headless instances (private XDG_RUNTIME_DIR / XDG_CONFIG_HOME /
XDG_STATE_HOME / HOME) so tests never touch a running markee or user config.
"""

import http.server
import json
import os
import re
import signal
import socket
import struct
import subprocess
import tempfile
import threading
import time
import unittest
import urllib.error
import urllib.request
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
MARKEE_BIN = REPO_ROOT / "markee"
PNG_SIG = b"\x89PNG\r\n\x1a\n"
LISTEN_RE = re.compile(r"API listening on http://[^:]+:(\d+)")


def _free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def _png_size(data: bytes) -> tuple[int, int]:
    assert data.startswith(PNG_SIG), "not a PNG"
    assert len(data) >= 24 and data[12:16] == b"IHDR"
    return struct.unpack(">II", data[16:24])


def _count_rgb(raw: bytes, pred) -> int:
    return sum(
        1 for i in range(0, len(raw), 3) if pred(raw[i], raw[i + 1], raw[i + 2])
    )


def _poll_frame(mk: "MarkeeInstance", pred, timeout: float = 3.0) -> bool:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        st, raw = mk.request("GET", "/frame?format=raw")
        if st == 200 and pred(raw):
            return True
        time.sleep(0.03)
    return False


class MarkeeInstance:
    """Context manager for an isolated headless ./markee process."""

    def __init__(self, *extra_args: str, env_overrides: dict[str, str] | None = None):
        self.extra_args = extra_args
        self.env_overrides = env_overrides or {}
        self.tmp: tempfile.TemporaryDirectory[str] | None = None
        self.proc: subprocess.Popen[str] | None = None
        self.port: int = 0
        self.env: dict[str, str] = {}
        self.stderr_text: str = ""

    def __enter__(self) -> "MarkeeInstance":
        self.tmp = tempfile.TemporaryDirectory(prefix="markee-e2e-")
        base = Path(self.tmp.name)
        run_dir = base / "run"
        cfg_dir = base / "cfg"
        state_dir = base / "state"
        home_dir = base / "home"
        tmp_dir = base / "tmp"
        for d in (run_dir, cfg_dir, state_dir, home_dir, tmp_dir):
            d.mkdir(mode=0o700)

        self.env = os.environ.copy()
        self.env.update(
            {
                "XDG_RUNTIME_DIR": str(run_dir),
                "XDG_CONFIG_HOME": str(cfg_dir),
                "XDG_STATE_HOME": str(state_dir),
                "HOME": str(home_dir),
                "TMPDIR": str(tmp_dir),
            }
        )
        self.env.pop("MARKEE_URL", None)
        self.env.pop("MARKEE_TOKEN", None)
        self.env.update(self.env_overrides)

        cmd = [str(MARKEE_BIN), "--headless", "--mute", *self.extra_args]
        self.proc = subprocess.Popen(
            cmd,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            env=self.env,
        )
        assert self.proc.stdout is not None
        deadline = time.monotonic() + 5.0
        lines: list[str] = []
        while time.monotonic() < deadline:
            line = self.proc.stdout.readline()
            if not line:
                break
            lines.append(line)
            m = LISTEN_RE.search(line)
            if m:
                self.port = int(m.group(1))
                break
        if self.port == 0:
            stderr = self.proc.stderr.read() if self.proc.stderr else ""
            self.stop()
            raise RuntimeError(
                f"markee did not print listening port.\nstdout={''.join(lines)}\nstderr={stderr}"
            )
        return self

    @property
    def url(self) -> str:
        return f"http://127.0.0.1:{self.port}"

    def request(
        self,
        method: str,
        path: str,
        body: bytes | None = None,
        headers: dict[str, str] | None = None,
    ) -> tuple[int, bytes]:
        req = urllib.request.Request(
            f"{self.url}{path}",
            data=body,
            headers=headers or {},
            method=method,
        )
        try:
            with urllib.request.urlopen(req, timeout=5) as resp:
                return resp.status, resp.read()
        except urllib.error.HTTPError as e:
            return e.code, e.read()

    def json(self, method: str, path: str, payload: dict | None = None, headers: dict[str, str] | None = None) -> tuple[int, dict]:
        hdrs = dict(headers or {})
        body = None
        if payload is not None:
            body = json.dumps(payload).encode("utf-8")
            hdrs.setdefault("Content-Type", "application/json")
        status, raw = self.request(method, path, body=body, headers=hdrs)
        return status, json.loads(raw.decode("utf-8"))

    def cli(self, *args: str, target: bool = True) -> subprocess.CompletedProcess[str]:
        cmd = [str(MARKEE_BIN), *args]
        if target:
            cmd.extend(["-H", "127.0.0.1", "-p", str(self.port)])
        return subprocess.run(cmd, env=self.env, capture_output=True, text=True, timeout=10)

    def stop(self) -> int:
        rc = 0
        if self.proc is not None:
            if self.proc.poll() is None:
                self.proc.send_signal(signal.SIGTERM)
                try:
                    rc = self.proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    self.proc.kill()
                    rc = self.proc.wait(timeout=5)
            else:
                rc = self.proc.returncode
            if self.proc.stdout:
                self.proc.stdout.close()
            if self.proc.stderr:
                self.stderr_text = self.proc.stderr.read()
                self.proc.stderr.close()
            self.proc = None
        return rc

    def __exit__(self, exc_type, exc, tb) -> None:
        self.stop()
        if self.tmp is not None:
            self.tmp.cleanup()
            self.tmp = None


@unittest.skipUnless(MARKEE_BIN.exists(), "./markee binary not built")
class TestMarkeeE2E(unittest.TestCase):
    def test_ephemeral_port_fake_time_and_rendered_frame(self) -> None:
        with MarkeeInstance(
            "--no-config",
            "--port",
            "0",
            "--fake-time",
            "--shape",
            "circle",
            "--case",
            "charcoal",
            "--zoom",
            "1.0",
        ) as mk:
            status, info = mk.json("GET", "/info")
            self.assertEqual(status, 200)
            self.assertEqual(info["width"], 72)
            self.assertEqual(info["height"], 16)
            self.assertIsNone(info["window"])
            self.assertEqual(info["fake_time_ms"], 0)

            # Notify with a 1s TTL, verify non-blank raw pixels, then expire via /debug/tick
            status, _ = mk.json("POST", "/notify", {"text": "HI", "color": "#ff0000", "ttl": 1})
            self.assertEqual(status, 200)
            status, raw_on = mk.request("GET", "/frame?format=raw")
            self.assertEqual(status, 200)
            self.assertEqual(len(raw_on), 72 * 16 * 3)
            self.assertTrue(any(raw_on), "expected lit pixels after /notify")

            # Rendered PNG snapshot works in headless mode and includes bezel/case
            status, png = mk.request("GET", "/frame?rendered=1")
            self.assertEqual(status, 200)
            w, h = _png_size(png)
            self.assertGreater(w, 72)
            self.assertGreater(h, 16)

            status, tick = mk.json("POST", "/debug/tick?ms=1500")
            self.assertEqual(status, 200)
            self.assertTrue(tick["ticked"])
            self.assertGreaterEqual(tick["now_ms"], 1500)
            _, info_after = mk.json("GET", "/info")
            self.assertGreaterEqual(info_after["fake_time_ms"], 1500)

            status, raw_off = mk.request("GET", "/frame?format=raw")
            self.assertEqual(status, 200)
            self.assertFalse(any(raw_off), "expected display cleared after TTL expired")

            self.assertEqual(mk.stop(), 0)

    def test_cli_subcommands_roundtrip(self) -> None:
        with MarkeeInstance("--no-config", "--port", "0", "--fake-time") as mk:
            r = mk.cli("info")
            self.assertEqual(r.returncode, 0, r.stderr)
            cli_info = json.loads(r.stdout)
            self.assertEqual((cli_info["width"], cli_info["height"]), (72, 16))

            r = mk.cli("say", "OK", "--color", "#00ff00")
            self.assertEqual(r.returncode, 0, r.stderr)
            status, raw = mk.request("GET", "/frame?format=raw")
            self.assertEqual(status, 200)
            self.assertTrue(any(raw))

            r = mk.cli("draw", '[{"op":"clear","color":"#0000ff"}]')
            self.assertEqual(r.returncode, 0, r.stderr)
            _, raw = mk.request("GET", "/frame?format=raw")
            self.assertEqual(raw[:3], b"\x00\x00\xff")

            r = mk.cli("clear")
            self.assertEqual(r.returncode, 0, r.stderr)
            _, raw = mk.request("GET", "/frame?format=raw")
            self.assertFalse(any(raw))

    def test_config_file_and_cli_override(self) -> None:
        with tempfile.TemporaryDirectory(prefix="markee-cfg-") as td:
            cfg = Path(td) / "custom.ini"
            cfg.write_text(
                "resolution = 48x12\n"
                "case = orange\n"
                "shape = flipdot\n"
                "zoom = 1.0\n",
                encoding="utf-8",
            )
            with MarkeeInstance("--config", str(cfg), "--port", "0", "--zoom", "2.0") as mk:
                status, info = mk.json("GET", "/info")
                self.assertEqual(status, 200)
                self.assertEqual(info["width"], 48)
                self.assertEqual(info["height"], 12)
                # Rendered snapshot reflects the 2.0 CLI zoom override (larger than 1x)
                status, png = mk.request("GET", "/frame?rendered=1")
                self.assertEqual(status, 200)
                w, h = _png_size(png)
                self.assertGreater(w, 96)
                self.assertGreater(h, 24)

    def test_control_socket_and_single_instance_handoff(self) -> None:
        port = _free_port()
        with MarkeeInstance("--no-config", "--port", str(port), "--token", "secret123") as mk:
            sock_path = Path(mk.env["XDG_RUNTIME_DIR"]) / f"markee-{port}.sock"
            self.assertTrue(sock_path.exists(), f"expected control socket {sock_path}")

            # TCP requires auth token
            status, _ = mk.request("GET", "/info")
            self.assertEqual(status, 401)
            status, _ = mk.request("GET", "/info", headers={"Authorization": "Bearer secret123"})
            self.assertEqual(status, 200)

            # Local CLI talks over the Unix control socket without needing --token
            r = mk.cli("info")
            self.assertEqual(r.returncode, 0, r.stderr)
            cli_info = json.loads(r.stdout)
            self.assertEqual((cli_info["width"], cli_info["height"]), (72, 16))

            # Second launch with a markee:// URL hands off to the first instance and exits 0
            handoff = subprocess.run(
                [
                    str(MARKEE_BIN),
                    "--headless",
                    "--no-config",
                    "--mute",
                    "--port",
                    str(port),
                    "markee://say?text=HI&color=ff0000",
                ],
                env=mk.env,
                capture_output=True,
                text=True,
                timeout=10,
            )
            self.assertEqual(handoff.returncode, 0, handoff.stderr)

            # Headless main loop drains appq at ~60 Hz; poll briefly for the handed-off draw
            deadline = time.monotonic() + 2.0
            lit = False
            while time.monotonic() < deadline:
                st, raw = mk.request(
                    "GET",
                    "/frame?format=raw",
                    headers={"Authorization": "Bearer secret123"},
                )
                if st == 200 and any(raw):
                    lit = True
                    break
                time.sleep(0.02)
            self.assertTrue(lit, "handed-off markee://say did not render")

            # Clean SIGTERM removes the owned control socket
            self.assertEqual(mk.stop(), 0)
            self.assertFalse(sock_path.exists(), "control socket should be unlinked on clean exit")

    def test_lua_applet_with_fake_time(self) -> None:
        with MarkeeInstance("--no-config", "--port", "0", "--fake-time") as mk:
            r = mk.cli("run", "life")
            self.assertEqual(r.returncode, 0, r.stderr)

            st, run_info = mk.json("GET", "/run")
            self.assertEqual(st, 200)
            self.assertEqual(run_info.get("running"), "life")

            # Advance fake time to let Lua applet draw frames
            for _ in range(3):
                st, _ = mk.json("POST", "/debug/tick?ms=200")
                self.assertEqual(st, 200)

            st, raw = mk.request("GET", "/frame?format=raw")
            self.assertEqual(st, 200)
            self.assertTrue(any(raw), "expected life applet to draw pixels")

            r = mk.cli("clear")
            self.assertEqual(r.returncode, 0, r.stderr)
            st, run_after = mk.json("GET", "/run")
            self.assertEqual(st, 200)
            self.assertIsNone(run_after.get("running"))

    def test_log_debug_traces_and_hides_token(self) -> None:
        secret = "tok-super-secret-999"
        with MarkeeInstance(
            "--no-config",
            "--port",
            "0",
            "--fake-time",
            "--log-debug",
            "--token",
            secret,
        ) as mk:
            hdrs = {"Authorization": f"Bearer {secret}"}
            st, _ = mk.request("GET", f"/info?token={secret}", headers=hdrs)
            self.assertEqual(st, 200)
            st, _ = mk.request("POST", "/run?app=life", headers=hdrs)
            self.assertEqual(st, 200)
            st, _ = mk.json("POST", "/debug/tick?ms=100", headers=hdrs)
            self.assertEqual(st, 200)
            st, _ = mk.request("POST", "/clear", headers=hdrs)
            self.assertEqual(st, 200)
            self.assertEqual(mk.stop(), 0)
            err = mk.stderr_text
            self.assertIn("[debug][main]", err)
            self.assertIn("[debug][http] GET /info", err)
            self.assertIn("[debug][lua] start life", err)
            self.assertNotIn(secret, err, "auth token must never appear in debug logs")

    def test_lua_uptime_applet_offline(self) -> None:
        code_box = [200]

        class Handler(http.server.BaseHTTPRequestHandler):
            def do_GET(self) -> None:
                self.send_response(code_box[0])
                self.end_headers()
                self.wfile.write(b"ok")

            def log_message(self, format: str, *args) -> None:  # noqa: A002
                pass

        srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        mock_port = srv.server_address[1]
        t = threading.Thread(target=srv.serve_forever, daemon=True)
        t.start()
        try:
            with tempfile.TemporaryDirectory(prefix="markee-uptime-") as td:
                cfg = Path(td) / "config.ini"
                cfg.write_text(
                    f"uptime_targets = api=http://127.0.0.1:{mock_port}/health\n",
                    encoding="utf-8",
                )
                with MarkeeInstance("--config", str(cfg), "--port", "0", "--fake-time") as mk:
                    st, _ = mk.request("POST", "/run?app=uptime")
                    self.assertEqual(st, 200)
                    # Wait for initial UP probe (green-dominant pixels)
                    self.assertTrue(
                        _poll_frame(
                            mk,
                            lambda raw: _count_rgb(raw, lambda r, g, b: g > 180 and r < 80) > 10,
                        ),
                        "expected green UP state from uptime applet",
                    )
                    # Flip target to HTTP 500 and advance past 30s poll interval
                    code_box[0] = 500
                    st, _ = mk.json("POST", "/debug/tick?ms=31000")
                    self.assertEqual(st, 200)
                    self.assertTrue(
                        _poll_frame(
                            mk,
                            lambda raw: _count_rgb(raw, lambda r, g, b: r > 180 and g < 80) > 10,
                        ),
                        "expected red DOWN state after HTTP 500",
                    )
        finally:
            srv.shutdown()
            srv.server_close()

    def test_lua_log_watch_applet_offline(self) -> None:
        with tempfile.TemporaryDirectory(prefix="markee-logwatch-") as td:
            log_file = Path(td) / "app.log"
            log_file.write_text("2026-12-08 INFO boot ok\n", encoding="utf-8")
            cfg = Path(td) / "config.ini"
            cfg.write_text(
                f"log_path = {log_file}\nlog_match = ERROR\n",
                encoding="utf-8",
            )
            with MarkeeInstance("--config", str(cfg), "--port", "0", "--fake-time") as mk:
                st, _ = mk.request("POST", "/run?app=log_watch")
                self.assertEqual(st, 200)
                # Initial 0-match state renders green (#22ee88)
                self.assertTrue(
                    _poll_frame(
                        mk,
                        lambda raw: _count_rgb(raw, lambda r, g, b: g > 180 and r < 80) > 5,
                    ),
                    "expected green 0-match state from log_watch",
                )
                # Append matching error line and tick past 0.5s poll interval
                with log_file.open("a", encoding="utf-8") as f:
                    f.write("2026-12-08 ERROR disk full\n")
                st, _ = mk.json("POST", "/debug/tick?ms=600")
                self.assertEqual(st, 200)
                self.assertTrue(
                    _poll_frame(
                        mk,
                        lambda raw: _count_rgb(raw, lambda r, g, b: r > 180 and g < 100) > 5,
                    ),
                    "expected red alert/match pixels after ERROR line appended",
                )

    def test_lua_git_watch_applet_offline(self) -> None:
        with tempfile.TemporaryDirectory(prefix="markee-gitwatch-") as td:
            repo = Path(td) / "repo"
            repo.mkdir()
            git_env = {
                **os.environ,
                "GIT_AUTHOR_NAME": "Test",
                "GIT_AUTHOR_EMAIL": "test@example.com",
                "GIT_COMMITTER_NAME": "Test",
                "GIT_COMMITTER_EMAIL": "test@example.com",
            }
            for args in (
                ["git", "init", "-q"],
                ["git", "checkout", "-q", "-b", "main"],
            ):
                subprocess.run(args, cwd=repo, env=git_env, check=True)
            (repo / "hello.txt").write_text("v1\n", encoding="utf-8")
            subprocess.run(["git", "add", "hello.txt"], cwd=repo, env=git_env, check=True)
            subprocess.run(["git", "commit", "-q", "-m", "init"], cwd=repo, env=git_env, check=True)

            cfg = Path(td) / "config.ini"
            cfg.write_text(f"git_repo = {repo}\n", encoding="utf-8")
            with MarkeeInstance("--config", str(cfg), "--port", "0", "--fake-time") as mk:
                st, _ = mk.request("POST", "/run?app=git_watch")
                self.assertEqual(st, 200)
                # Clean repo renders teal/green (#38e8b0)
                self.assertTrue(
                    _poll_frame(
                        mk,
                        lambda raw: _count_rgb(raw, lambda r, g, b: g > 180 and b > 120 and r < 100) > 5,
                    ),
                    "expected clean teal/green state from git_watch",
                )
                # Dirty the working tree and tick past 5s poll interval
                (repo / "hello.txt").write_text("v2 dirty\n", encoding="utf-8")
                st, _ = mk.json("POST", "/debug/tick?ms=5500")
                self.assertEqual(st, 200)
                # Dirty repo renders amber (#ffbf00 / high R+G, low B)
                self.assertTrue(
                    _poll_frame(
                        mk,
                        lambda raw: _count_rgb(raw, lambda r, g, b: r > 180 and g > 100 and b < 60) > 5,
                    ),
                    "expected amber dirty state from git_watch",
                )

    def test_codex_hook_lifecycle(self) -> None:
        events = [
            {"hook_event_name": "SessionStart"},
            {"hook_event_name": "UserPromptSubmit", "prompt": "Fix the build"},
            {"hook_event_name": "PermissionRequest", "tool_name": "Bash"},
            {"hook_event_name": "PostToolUse", "tool_name": "Bash", "tool_input": {"command": "make"}},
            {"hook_event_name": "PostToolUse", "tool_name": "apply_patch",
             "tool_input": {"patch": "*** Begin Patch\n*** Update File: main.c\n*** End Patch"}},
            {"hook_event_name": "Stop", "last_assistant_message": "Fixed the build"},
        ]
        with MarkeeInstance("--no-config", "--port", "0", "--fake-time") as mk:
            previous = None
            for event in events:
                with self.subTest(event=event):
                    r = subprocess.run(
                        [str(MARKEE_BIN), "codex-hook", "--mute", "-H", "127.0.0.1", "-p", str(mk.port)],
                        input=json.dumps(dict(event, session_id="e2e-codex", cwd="/tmp/demo")),
                        env=mk.env, capture_output=True, text=True, timeout=10,
                    )
                    self.assertEqual(r.returncode, 0, r.stderr)
                    self.assertEqual(r.stdout, "")
                    status, frame = mk.request("GET", "/frame?format=raw")
                    self.assertEqual(status, 200)
                    self.assertTrue(any(frame))
                    self.assertNotEqual(frame, previous)
                    previous = frame

    def test_builtin_hooks_e2e(self) -> None:
        with MarkeeInstance("--no-config", "--port", "0", "--fake-time") as mk:
            claude_payload = json.dumps(
                {
                    "hook_event_name": "PostToolUse",
                    "tool_name": "Bash",
                    "tool_input": {"command": "make test"},
                    "cwd": "/tmp/demo",
                    "session_id": "e2e-s1",
                }
            )
            r = subprocess.run(
                [str(MARKEE_BIN), "claude-hook", "--mute", "-H", "127.0.0.1", "-p", str(mk.port)],
                input=claude_payload,
                env=mk.env,
                capture_output=True,
                text=True,
                timeout=10,
            )
            self.assertEqual(r.returncode, 0, r.stderr)
            st, raw = mk.request("GET", "/frame?format=raw")
            self.assertEqual(st, 200)
            self.assertTrue(any(raw), "expected claude-hook to render pixels")

            mk.cli("clear")
            agy_payload = json.dumps(
                {
                    "hookEventName": "Stop",
                    "cwd": "/tmp/demo",
                    "conversationId": "e2e-c1",
                    "terminationReason": "COMPLETE",
                }
            )
            r = subprocess.run(
                [str(MARKEE_BIN), "antigravity-hook", "--mute", "-H", "127.0.0.1", "-p", str(mk.port)],
                input=agy_payload,
                env=mk.env,
                capture_output=True,
                text=True,
                timeout=10,
            )
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertEqual(json.loads(r.stdout), {"decision": "allow"})
            st, raw = mk.request("GET", "/frame?format=raw")
            self.assertEqual(st, 200)
            self.assertTrue(any(raw), "expected antigravity-hook to render pixels")

    def test_bad_cli_args_exit_nonzero(self) -> None:
        for bad_args in (
            ["--port", "99999"],
            ["--resolution", "notxvalid"],
            ["--case", "nope"],
        ):
            r = subprocess.run(
                [str(MARKEE_BIN), "--no-config", *bad_args],
                capture_output=True,
                text=True,
                timeout=5,
            )
            self.assertNotEqual(r.returncode, 0, f"expected nonzero for {bad_args}")
            self.assertTrue(r.stderr.strip(), f"expected stderr message for {bad_args}")


if __name__ == "__main__":
    unittest.main()
