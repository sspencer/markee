#!/usr/bin/env python3
"""PreToolUse hook: stop edits to vendored and generated files.

Exit 2 blocks the Edit/Write call and sends the message to Claude.
"""

import json
import os
import sys

BLOCKED_DIRS = ("third_party/", "build/", ".codegraph/", ".git/")


def main() -> int:
    try:
        event = json.load(sys.stdin)
    except (json.JSONDecodeError, ValueError):
        return 0
    path = (event.get("tool_input") or {}).get("file_path") or ""
    if not path:
        return 0
    root = os.environ.get("CLAUDE_PROJECT_DIR") or event.get("cwd") or os.getcwd()
    rel = os.path.relpath(os.path.abspath(path), os.path.abspath(root))
    if rel.startswith(".."):
        return 0
    if rel.startswith(BLOCKED_DIRS):
        print(f"Blocked: {rel} is vendored or generated. Do not edit it. "
              "Change the markee sources in src/ or include/ instead.", file=sys.stderr)
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main())
