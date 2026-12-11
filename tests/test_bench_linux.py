"""Offline unit tests for tests/bench_linux.py parsing, saving, and A/B comparison."""

import contextlib
import io
import json
import os
import stat
import sys
import tempfile
import unittest
from pathlib import Path

TESTS_DIR = Path(__file__).resolve().parent
if str(TESTS_DIR) not in sys.path:
    sys.path.insert(0, str(TESTS_DIR))

import bench_linux  # noqa: E402


SAMPLE_STDOUT_BASE = """\
META,raylib,init_ms=110.50,retains_frame=0,gl_renderer=TestGPU 1000,gl_version=4.6 Core
RESULT,raylib,square@1x,768x216,1,1000.00,990.00,1100.00,600.00,500.00,1000.0,2320,300.00
RESULT,raylib,circle@1x,768x216,1,2000.00,1980.00,2200.00,1200.00,1000.00,500.0,3400,600.00
RESULT,raylib,circle@2x,1536x432,2,4000.00,3950.00,4300.00,1400.00,1100.00,250.0,3400,2400.00
MEM,raylib,peak_rss_mb=48.50
"""

SAMPLE_STDOUT_FAST = """\
META,raylib,init_ms=105.00,retains_frame=0,gl_renderer=TestGPU 1000,gl_version=4.6 Core
RESULT,raylib,square@1x,768x216,1,500.00,490.00,550.00,300.00,250.00,2000.0,2320,150.00
RESULT,raylib,circle@1x,768x216,1,1000.00,980.00,1100.00,600.00,500.00,1000.0,1200,300.00
RESULT,raylib,circle@2x,1536x432,2,2000.00,1950.00,2150.00,700.00,550.00,500.0,1200,1200.00
MEM,raylib,peak_rss_mb=46.00
"""


def _write_fake_bench_bin(path: Path, stdout_text: str) -> None:
    script = "#!/bin/sh\ncat <<'EOF'\n" + stdout_text + "EOF\n"
    path.write_text(script, encoding="utf-8")
    path.chmod(path.stat().st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)


class TestBenchLinux(unittest.TestCase):
    def test_parse_bench_output(self) -> None:
        meta, rows = bench_linux.parse_bench_output(SAMPLE_STDOUT_BASE)
        self.assertEqual(meta["backend"], "raylib")
        self.assertEqual(meta["init_ms"], "110.50")
        self.assertEqual(meta["peak_rss_mb"], "48.50")
        self.assertEqual(meta["gl_renderer"], "TestGPU 1000")
        self.assertEqual(len(rows), 3)
        self.assertEqual(rows[1]["label"], "circle@1x")
        self.assertEqual(rows[1]["shapes"], 3400)
        self.assertAlmostEqual(rows[1]["gpu_us"], 600.0)

    def test_aggregate_rounds_takes_median(self) -> None:
        m1, r1 = bench_linux.parse_bench_output(SAMPLE_STDOUT_BASE)
        m2, r2 = bench_linux.parse_bench_output(SAMPLE_STDOUT_FAST)
        # Third round slightly slower than base so median is base.
        slow = SAMPLE_STDOUT_BASE.replace("1000.00", "3000.00").replace("2000.00", "6000.00")
        m3, r3 = bench_linux.parse_bench_output(slow)
        meta, agg = bench_linux.aggregate_rounds([(m1, r1), (m2, r2), (m3, r3)])
        self.assertEqual(meta["init_ms"], "110.50")
        self.assertAlmostEqual(agg[0]["wall_us"], 1000.0)
        self.assertAlmostEqual(agg[1]["wall_us"], 2000.0)

    def test_save_auto_compare_offline_compare_and_list(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            bench_dir = tmp_path / ".bench"
            bin_base = tmp_path / "bench_base"
            bin_fast = tmp_path / "bench_fast"
            _write_fake_bench_bin(bin_base, SAMPLE_STDOUT_BASE)
            _write_fake_bench_bin(bin_fast, SAMPLE_STDOUT_FAST)

            # 1. Save baseline
            buf = io.StringIO()
            with contextlib.redirect_stdout(buf):
                rc = bench_linux.main([
                    str(bin_base),
                    "--bench-dir", str(bench_dir),
                    "--save", "baseline",
                    "--note", "initial baseline",
                    "--no-color",
                ])
            self.assertEqual(rc, 0)
            self.assertTrue((bench_dir / "baseline.json").is_file())
            self.assertIn("Linux Raylib/OpenGL Benchmark", buf.getvalue())

            # 2. Run fast binary -> automatically compares against .bench/baseline.json
            buf = io.StringIO()
            with contextlib.redirect_stdout(buf):
                rc = bench_linux.main([
                    str(bin_fast),
                    "--bench-dir", str(bench_dir),
                    "--save", "fast",
                    "--json",
                ])
            self.assertEqual(rc, 0)
            comp = json.loads(buf.getvalue())
            self.assertAlmostEqual(comp["summary"]["wall_1x_speedup"], 2.0, places=3)
            self.assertAlmostEqual(comp["summary"]["wall_2x_speedup"], 2.0, places=3)
            self.assertAlmostEqual(comp["summary"]["cpu_speedup"], 2.0, places=3)
            self.assertAlmostEqual(comp["summary"]["gpu_speedup"], 2.0, places=3)

            # 3. Offline --compare between two saved runs
            buf = io.StringIO()
            with contextlib.redirect_stdout(buf):
                rc = bench_linux.main([
                    "--bench-dir", str(bench_dir),
                    "--compare", "baseline", "fast",
                    "--no-color",
                ])
            self.assertEqual(rc, 0)
            out = buf.getvalue()
            self.assertIn("2.00x", out)
            self.assertIn("+100.0%", out)
            self.assertIn("initial baseline", out)

            # 4. --list shows both saved runs
            buf = io.StringIO()
            with contextlib.redirect_stdout(buf):
                rc = bench_linux.main(["--bench-dir", str(bench_dir), "--list"])
            self.assertEqual(rc, 0)
            out = buf.getvalue()
            self.assertIn("baseline", out)
            self.assertIn("fast", out)

            # 5. Live A/B --compare-bins with 2 interleaved rounds
            buf = io.StringIO()
            with contextlib.redirect_stdout(buf):
                rc = bench_linux.main([
                    "--compare-bins", str(bin_base), str(bin_fast),
                    "--rounds", "2",
                    "--json",
                ])
            self.assertEqual(rc, 0)
            ab = json.loads(buf.getvalue())
            self.assertAlmostEqual(ab["summary"]["wall_all_speedup"], 2.0, places=3)

    def test_resolve_run_path_rejects_traversal(self) -> None:
        bench_dir = Path("/tmp/bench")
        self.assertEqual(bench_linux.resolve_run_path("baseline", bench_dir), bench_dir / "baseline.json")
        self.assertEqual(bench_linux.resolve_run_path("custom.json", bench_dir), Path("custom.json"))
        with self.assertRaises(ValueError):
            bench_linux.resolve_run_path("..", bench_dir)


if __name__ == "__main__":
    unittest.main()
