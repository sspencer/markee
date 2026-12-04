"""Unit and HTTP integration tests for examples/skills/markee-status/scripts/update_status.py."""

import http.server
import importlib.util
import json
import os
import subprocess
import sys
import threading
import unittest
from pathlib import Path
from typing import Any, Dict, List, Tuple

REPO_ROOT = Path(__file__).resolve().parent.parent
SCRIPT_PATH = REPO_ROOT / "examples" / "skills" / "markee-status" / "scripts" / "update_status.py"

spec = importlib.util.spec_from_file_location("update_status", SCRIPT_PATH)
assert spec and spec.loader
update_status = importlib.util.module_from_spec(spec)
spec.loader.exec_module(update_status)


class MockMarkeeServer:
    def __init__(self, width: int = 72, height: int = 16):
        self.width = width
        self.height = height
        self.requests: List[Tuple[str, str, Any]] = []
        outer = self

        class Handler(http.server.BaseHTTPRequestHandler):
            def log_message(self, format: str, *args: Any) -> None:
                pass

            def do_GET(self) -> None:
                outer.requests.append(("GET", self.path, None))
                if self.path == "/info":
                    body = json.dumps({
                        "width": outer.width,
                        "height": outer.height,
                        "fonts": {"small": {"height": 5}, "prop": {"height": 9}},
                    }).encode("utf-8")
                    self.send_response(200)
                    self.send_header("Content-Type", "application/json")
                    self.end_headers()
                    self.wfile.write(body)
                else:
                    self.send_response(404)
                    self.end_headers()

            def do_POST(self) -> None:
                length = int(self.headers.get("Content-Length", "0"))
                raw = self.rfile.read(length) if length > 0 else b""
                payload = json.loads(raw.decode("utf-8")) if raw else None
                outer.requests.append(("POST", self.path, payload))
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.end_headers()
                self.wfile.write(b'{"ok":true}')

        self._srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.url = f"http://127.0.0.1:{self._srv.server_address[1]}"
        self._thread = threading.Thread(target=self._srv.serve_forever, daemon=True)

    def __enter__(self) -> "MockMarkeeServer":
        self._thread.start()
        return self

    def __exit__(self, *args: Any) -> None:
        self._srv.shutdown()
        self._srv.server_close()
        self._thread.join(timeout=2.0)


class TestUpdateStatus(unittest.TestCase):
    def test_sanitize_ascii_transliterates_common_unicode(self) -> None:
        self.assertEqual(
            update_status.sanitize_ascii("Fix\u2014chunked \u201cupload\u201d \u2192 ok\u2026"),
            'Fix-chunked "upload" -> ok...',
        )
        self.assertEqual(update_status.sanitize_ascii("72\u00d716\u00a0panel\n\tready"), "72x16 panel ready")
        self.assertEqual(update_status.sanitize_ascii("emoji \U0001f680"), "emoji ?")

    def test_build_ops_2line_and_scroll_last(self) -> None:
        ops = update_status.build_ops(
            header="feat/add-flag",
            message="This is a deliberately long status message for scrolling",
            detail="extra detail",
            icon="bolt",
            color="#ffb000",
            progress=150,  # clamps to 100
            size=(72, 16),
        )
        self.assertEqual(ops[0]["op"], "clear")
        progress_ops = [op for op in ops if op["op"] == "progress"]
        self.assertEqual(len(progress_ops), 1)
        self.assertEqual(progress_ops[0]["value"], 100)
        # Scrolling op MUST be last
        self.assertEqual(ops[-1]["op"], "text")
        self.assertEqual(ops[-1].get("scroll"), 1)
        self.assertEqual(sum(1 for op in ops if "scroll" in op), 1)

    def test_build_ops_3line_layout(self) -> None:
        ops = update_status.build_ops(
            header="main",
            message="Committing",
            detail="add flipdot",
            icon="star",
            color="#33ddff",
            progress=90,
            size=(80, 28),
        )
        text_ops = [op for op in ops if op["op"] == "text"]
        self.assertEqual(len(text_ops), 3)
        self.assertEqual(text_ops[1]["text"], "Committing")
        self.assertEqual(text_ops[2]["text"], "add flipdot")

    def test_combine_two_line_deduplicates_overlapping_detail(self) -> None:
        # Non-overlapping short detail stays combined
        self.assertEqual(
            update_status.combine_two_line("Commit", "add flipdot", 120),
            "Commit: add flipdot",
        )
        # Overlapping message + detail on narrow 72px panel avoids redundant concatenation
        self.assertEqual(
            update_status.combine_two_line(
                "Commit rgb() parser", "Support CSS rgb() color strings", 59
            ),
            "Support CSS rgb() color strings",
        )
        # Non-overlapping long message + detail preserves both
        self.assertEqual(
            update_status.combine_two_line("Committing", "add CSS rgb() color parsing", 59),
            "Committing: add CSS rgb() color parsing",
        )

    def test_cli_help_lists_all_states(self) -> None:
        proc = subprocess.run(
            [sys.executable, str(SCRIPT_PATH), "--help"],
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertEqual(proc.returncode, 0)
        for state in update_status.STATES:
            self.assertIn(state, proc.stdout)

    def test_cli_http_roundtrip_and_alerts(self) -> None:
        with MockMarkeeServer(width=72, height=16) as srv:
            env = {k: v for k, v in os.environ.items() if not k.startswith("MARKEE_")}
            proc = subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT_PATH),
                    "Tests pass",
                    "--state",
                    "done",
                    "--progress",
                    "100",
                    "--url",
                    srv.url,
                    "--no-config",
                    "--no-label",
                ],
                capture_output=True,
                text=True,
                env=env,
                check=False,
            )
            self.assertEqual(proc.returncode, 0, proc.stderr)
            paths = [(m, p) for m, p, _ in srv.requests]
            self.assertEqual(paths, [("GET", "/info"), ("POST", "/draw"), ("POST", "/alert/ding")])

            # --mute skips /alert
            srv.requests.clear()
            proc = subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT_PATH),
                    "Quiet done",
                    "--state",
                    "done",
                    "--mute",
                    "--url",
                    srv.url,
                    "--no-config",
                    "--no-label",
                ],
                capture_output=True,
                text=True,
                env=env,
                check=False,
            )
            self.assertEqual(proc.returncode, 0, proc.stderr)
            paths = [(m, p) for m, p, _ in srv.requests]
            self.assertEqual(paths, [("GET", "/info"), ("POST", "/draw")])

            # --clear posts /clear
            srv.requests.clear()
            proc = subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT_PATH),
                    "--clear",
                    "--url",
                    srv.url,
                    "--no-config",
                ],
                capture_output=True,
                text=True,
                env=env,
                check=False,
            )
            self.assertEqual(proc.returncode, 0, proc.stderr)
            self.assertEqual([(m, p) for m, p, _ in srv.requests], [("POST", "/clear")])

    def test_offline_exit_code_default_vs_strict(self) -> None:
        env = {k: v for k, v in os.environ.items() if not k.startswith("MARKEE_")}
        base = [
            sys.executable,
            str(SCRIPT_PATH),
            "Offline check",
            "--url",
            "http://127.0.0.1:1",
            "--no-config",
        ]
        self.assertEqual(subprocess.run(base, env=env, capture_output=True, check=False).returncode, 0)
        self.assertNotEqual(
            subprocess.run(base + ["--strict"], env=env, capture_output=True, check=False).returncode,
            0,
        )


if __name__ == "__main__":
    unittest.main()
