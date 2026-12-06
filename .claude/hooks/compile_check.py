#!/usr/bin/env python3
"""PostToolUse hook: compile-check an edited C or Objective-C file.

Claude Code sends the hook event as JSON on stdin. When the edited file is a
markee source file, this script runs the compiler with -fsyntax-only and the
same warning flags as CI (-Werror). On errors it prints them to stderr and
exits 2, so Claude sees the errors and fixes them. In all other cases it
exits 0.
"""

import json
import os
import platform
import shutil
import subprocess
import sys

WARN = ["-Wall", "-Wextra", "-Wpedantic", "-Werror"]


def main() -> int:
    try:
        event = json.load(sys.stdin)
    except (json.JSONDecodeError, ValueError):
        return 0
    path = (event.get("tool_input") or {}).get("file_path") or ""
    root = os.environ.get("CLAUDE_PROJECT_DIR") or event.get("cwd") or os.getcwd()
    if not path or not os.path.isfile(path):
        return 0
    rel = os.path.relpath(os.path.realpath(path), os.path.realpath(root))
    if rel.startswith(".."):
        return 0

    darwin = platform.system() == "Darwin"
    cc = os.environ.get("CC") or shutil.which("cc") or "cc"
    inc = ["-I" + os.path.join(root, "include"), "-isystem", os.path.join(root, "third_party")]
    name = os.path.basename(rel)

    if rel.endswith(".c") and (rel.startswith("src/") or rel.startswith("tests/")):
        extra = []
        if rel.startswith("tests/fuzz/"):
            extra = ["-DFUZZ_STANDALONE", "-I" + os.path.join(root, "tests", "fuzz")]
        if name == "backend_raylib.c":
            if darwin:
                return 0  # raylib backend is not built on macOS
            try:
                extra += subprocess.run(["pkg-config", "--cflags", "raylib"], capture_output=True,
                                        text=True, timeout=10).stdout.split()
            except (OSError, subprocess.SubprocessError):
                pass
        cmd = [cc, "-std=c11", *WARN, *inc, *extra, "-fsyntax-only", path]
    elif rel.endswith(".m") and darwin and (rel.startswith("src/") or rel.startswith("tests/")):
        cmd = [cc, "-Wall", "-Wextra", "-Werror", "-fobjc-arc", *inc, "-fsyntax-only", path]
    else:
        return 0

    try:
        proc = subprocess.run(cmd, capture_output=True, text=True, timeout=60, cwd=root)
    except (OSError, subprocess.SubprocessError) as exc:
        print(f"compile_check: could not run compiler: {exc}", file=sys.stderr)
        return 0
    if proc.returncode != 0:
        out = (proc.stderr or proc.stdout).strip()
        print(f"Compile check failed for {rel} (CI uses -Werror):\n{out[-6000:]}", file=sys.stderr)
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main())
