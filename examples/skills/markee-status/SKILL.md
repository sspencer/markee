---
name: markee-status
description: >-
  Keep a desk markee LED display updated with live AI coding progress—the
  active git branch, current work step, short commit summary, and done/waiting/error
  states—so the user can tell what is happening at a glance while the agent works.
  Use when solving coding tasks while markee is running or when the user asks for
  live status updates on their markee display.
---

# Markee Status Display

Show concise, glanceable progress on the user's `markee` LED matrix while
working on a prompt so they always know what branch you are on, what phase you
are in, or what you are about to commit.

## Helper Script

Run [update_status.py](./scripts/update_status.py) via your shell tool:

```bash
python3 <skill-dir>/scripts/update_status.py "<short message>" [--detail "<line 3>"] [--state STATE] [--progress 0..100]
```

- Queries `GET /info` first to adapt to the live display dimensions:
  - **2-line displays** (e.g. `72×16`): branch/header on row 1, status message on row 2.
  - **3-line displays** (`height >= 24`, e.g. `80×24`): branch/header on row 1, primary message on row 2, and either `--detail` or automatic word-wrap continuation on row 3.
- Automatically detects the current **git branch** (or directory name) for the
  top line; override with `--branch <label>`.
- Text that exceeds the display width scrolls **once** (`scroll: 1`), then stays
  fixed left-aligned with the start of the string visible and the tail clipped.
- Respects `MARKEE_URL`, `MARKEE_HOST`, `MARKEE_PORT`, and `MARKEE_TOKEN`.
- Uses a 2-second timeout and exits `0` even if `markee` is not running, so a
  closed display never interrupts your work.

## When to Update

Push an update at **meaningful phase transitions**—not on every individual file
read or command:

1. **Starting work:** Show the goal or area being investigated.
   ```bash
   python3 <skill-dir>/scripts/update_status.py "Reading HTTP parser" --state working
   ```
2. **Switching or creating a branch / editing code:**
   ```bash
   python3 <skill-dir>/scripts/update_status.py "Fixing chunked upload" --state working --progress 40
   ```
3. **Running builds or tests:**
   ```bash
   python3 <skill-dir>/scripts/update_status.py "Running test suite" --state testing --progress 75
   ```
4. **Before committing:** Show a short version of the commit message (on `80×24` displays, `--detail` puts the summary on line 3; on `72×16` it combines cleanly and scrolls once).
   ```bash
   python3 <skill-dir>/scripts/update_status.py "Committing" --detail "add flipdot style" --state commit --progress 90
   ```
5. **Waiting on the user** (plays a gentle chime):
   ```bash
   python3 <skill-dir>/scripts/update_status.py "Need your input" --state waiting
   ```
6. **Finished or blocked** (plays a ding on `done`, bell on `error`):
   ```bash
   python3 <skill-dir>/scripts/update_status.py "Committed + tests ok" --state done
   python3 <skill-dir>/scripts/update_status.py "Tests failed (2)" --state error
   ```

Pass `--mute` to silence chimes if the user prefers quiet updates, or `--clear`
to blank the panel.

## Writing Good LED Messages

The panel is typically **72×16** (2 lines) or **80×24** (3 lines):

- Keep messages to **2–5 words** (~10–28 ASCII characters). On 24+ px tall
  displays a longer message wraps across lines 2 and 3; anything still wider
  than the line scrolls once and rests left-aligned with the start visible.
- Lead with the verb or milestone: `"Fix GIF bounds"`, `"Run make sanitize"`,
  `"Commit: add daemon flag"`, `"PR #9 ready"`.
- Avoid raw file paths, long hashes, or multi-sentence explanations.
- Use plain ASCII (the bitmap font renders non-ASCII characters as `?`).

## States

| `--state` | Icon | Color | Default sound | Use for |
|---|---|---|---|---|
| `working` | `bolt` | amber | none | Reading, planning, editing code |
| `testing` | `play` | blue | none | Compiling, linting, running tests |
| `commit` | `star` | cyan | none | Preparing or creating a commit / PR |
| `waiting` | `bell` | orange | `chime` | Asking a question or waiting for approval |
| `done` | `check` | green | `ding` | Task complete |
| `error` | `cross` | red | `bell` | Blocked, build/test failure |

## Fallback (CLI or MCP)

If you cannot run the Python script directly:
- **CLI:** `markee say "Fix auth bug" --color amber`
- **MCP (`examples/mcp_server.py`):** call `markee_say` with `text`, `color`,
  and `icon`.
