# Examples

All 16 display applets in [`examples/lua/`](../examples/lua) run directly inside `markee` on its embedded **Lua 5.4** runtime — start any of them from the native **Run** menu, `markee run <app>`, or `POST /run?app=<app>`, with no Python required. The Claude Code, Codex and Antigravity hooks are also built directly into the `markee` binary (see [Built-in agent hooks](#built-in-agent-hooks)).

For external scripting over HTTP from Node.js, Python, Go, or Ruby, see [`examples/clients/`](../examples/clients/README.md). Standalone external bridges (`run.py`, `notify_bridge.py`, `mcp_server.py`) remain in [`examples/`](../examples).

The screenshots are 72×16 frames read back from markee with `GET /frame?format=raw`.

| | |
|---|---|
| **Agent hooks (built in)** | [markee claude-hook](#markee-claude-hook) · [markee codex-hook](#markee-codex-hook) · [markee antigravity-hook](#markee-antigravity-hook) |
| **Status and alerts** | [markee-status skill](#skillsmarkee-status) · [run](#runpy) · [git_watch](#git_watchlua) · [pr_watch](#pr_watchlua) · [uptime](#uptimelua) · [log_watch](#log_watchlua) · [notify_bridge](#notify_bridgepy) · [mcp_server](#mcp_serverpy) |
| **Everyday info** | [clock](#clocklua) · [weather](#weatherlua) · [sky](#skylua) · [next_meeting](#next_meetinglua) · [pomodoro](#pomodorolua) · [now_playing](#now_playinglua) · [sysmon](#sysmonlua) · [carousel](#carousellua) |
| **Graphics and play** | [plasma](#plasmalua) · [life](#lifelua) · [shapes](#shapeslua) · [jump](#jumplua) · [ops.json](#opsjson) |

---

## Built-in agent hooks

`markee claude-hook`, `markee codex-hook` and `markee antigravity-hook` are subcommands of the `markee` binary backed by an embedded Lua script ([`examples/lua/hooks.lua`](../examples/lua/hooks.lua)) and a small C transport shim, so they start instantly and need nothing else installed. Each run reads one hook event as JSON on stdin, updates the running display, and exits.

**Install first.** Agents run hook commands themselves, so `markee` has to be installed where they can find it:

```bash
make install          # installs to ~/.local/bin (or /usr/local/bin); see "make help"
command -v markee     # check that it is on your PATH
```

Agents don't always start hooks with your interactive shell's `PATH`. If nothing shows up on the display, put the full path in the hook command (for example `/home/you/.local/bin/markee claude-hook`). **On macOS, if you run `Markee.app`, point the hook at the binary inside the app**: `/Applications/Markee.app/Contents/MacOS/markee claude-hook` (or `~/Applications/...` if that's where `make install` put it). That way the hook doesn't depend on the agent's `PATH`, and it always matches the version of the app you're running. The hooks are in markee releases after 1.1.1; older builds, including the packaged 1.1.1, don't have these subcommands. The hooks find the display the same way the client subcommands do (`--url` / `MARKEE_URL`, `-H`/`-p`, `MARKEE_HOST`/`MARKEE_PORT`, `config.ini`, or `--discover`). With discovery, the address found is cached in `${TMPDIR:-/tmp}/markee-mdns-cache.json` and looked up again if that display stops answering. Per-session state is kept in `${TMPDIR:-/tmp}/markee-claude-<session>.json` and `markee-antigravity-<conversation>.json`.

### markee codex-hook

Merge these [Codex hooks](https://developers.openai.com/codex/hooks) into `~/.codex/hooks.json` or a trusted project's `.codex/hooks.json`. Keep any existing handlers in each event array. Use the absolute path to the rebuilt binary if needed. Start a new Codex session and review the commands in `/hooks`.

```json
{
  "hooks": {
    "SessionStart": [{"hooks": [{"type": "command", "command": "markee codex-hook"}]}],
    "UserPromptSubmit": [{"hooks": [{"type": "command", "command": "markee codex-hook"}]}],
    "PermissionRequest": [{"hooks": [{"type": "command", "command": "markee codex-hook"}]}],
    "PostToolUse": [{"hooks": [{"type": "command", "command": "markee codex-hook"}]}],
    "Stop": [{"hooks": [{"type": "command", "command": "markee codex-hook"}]}]
  }
}
```

The panel shows **READY**, **Thinking...**, **NEEDS YOU** for permission requests, tool activity and **DONE** with elapsed time. The hook leaves approval decisions to Codex. It uses event data only and keeps state in `${TMPDIR:-/tmp}/markee-codex-<session>.json`. Prompt excerpts, shell commands, filenames and reply text can appear on the display. Use `--mute` to silence alerts.

Try it with Markee running:

```bash
echo '{"hook_event_name":"UserPromptSubmit","cwd":"/src/myapp","session_id":"demo","prompt":"Run tests"}' | markee codex-hook
```

### markee claude-hook

![markee claude-hook: check mark, MYAPP, DONE 3S](examples/claude_hook.png)

A [Claude Code hook](https://docs.claude.com/en/docs/claude-code/hooks) that streams live agent activity to your display (alias `markee claude-hooks`). Like `markee antigravity-hook`, it queries `GET /info` on each update to adapt to the panel size (2 lines at height `16`, 3 lines at height `24+`), showing:

- **READY** (blue) on `SessionStart`
- **Thinking...** and prompt context on `UserPromptSubmit`
- Live tool activity on `PostToolUse`: **Read N: files**, **Edit N: files**, **Ran: command**, `TodoWrite` tasks, subagents, plus latest thinking / narration tailed incrementally from `transcript_path`
- Tool failure details on `PostToolUseFailure`
- **NEEDS YOU** (orange, with a chime, plus the message on 3-line panels) on `Notification` or `AskUserQuestion`
- **DONE** with turn duration and action counts (green, with a ding) on `Stop`, automatically clearing after 30s if nothing else draws

The top row shows `PROJECT` (or `LABEL:PROJECT` when `--label` / `MARKEE_LABEL` / `config.ini` `label` is set) plus compact `R`/`E`/`C` counters when they fit. Long lines scroll **once** (`scroll: 1`) and rest left-aligned with the right side clipped—no line ever scrolls continuously. The hook reads `~/.config/markee/config.ini` defaults, supports `--discover` / `MARKEE_HOST=auto` for mDNS/Bonjour LAN discovery, gives up on each request to markee after 2 seconds, and always exits 0.

Add this to `~/.claude/settings.json` (or a project's `.claude/settings.json`), using the full path to `markee` if it isn't on the agent's `PATH` (on macOS with `Markee.app`, replace each `markee claude-hook` with `/Applications/Markee.app/Contents/MacOS/markee claude-hook`):

```json
{
  "hooks": {
    "SessionStart":       [{"hooks": [{"type": "command", "command": "markee claude-hook"}]}],
    "UserPromptSubmit":   [{"hooks": [{"type": "command", "command": "markee claude-hook"}]}],
    "PreToolUse":         [{"matcher": "AskUserQuestion", "hooks": [{"type": "command", "command": "markee claude-hook"}]}],
    "PostToolUse":        [{"matcher": "*", "hooks": [{"type": "command", "command": "markee claude-hook"}]}],
    "PostToolUseFailure": [{"matcher": "*", "hooks": [{"type": "command", "command": "markee claude-hook"}]}],
    "Notification":       [{"matcher": "permission_prompt|idle_prompt|elicitation_dialog|agent_needs_input", "hooks": [{"type": "command", "command": "markee claude-hook"}]}],
    "Stop":               [{"hooks": [{"type": "command", "command": "markee claude-hook"}]}]
  }
}
```

Try it without Claude Code:

```bash
echo '{"hook_event_name":"PostToolUse","cwd":"/src/myapp","session_id":"t","tool_name":"Edit","tool_input":{"file_path":"/src/myapp/main.c"}}' | markee claude-hook --label laptop
```

Add `--mute` for silent updates, `--label <name>` to identify the machine, `--discover` (or `MARKEE_HOST=auto`) for LAN discovery, `--speed <px/s>`, `--max-chars <n>`, or `--clear-after <sec>` (default `30`, `0` disables auto-clear on `Stop`). Run `markee claude-hook --help` for every option.

### markee antigravity-hook

![markee antigravity-hook: lightning bolt, MYAPP, WORKING](examples/antigravity_hook.png)

A [Google Antigravity hook](https://antigravity.google/docs/hooks) that streams live agent activity to your display (alias `markee antigravity-hooks`). It queries `GET /info` on each update to adapt to the panel size (2 lines at height `16`, 3 lines at height `24+`), showing:

- **READY** (blue) on `SessionStart`
- **Thinking** with elapsed time and the latest thought or progress note on `PreInvocation` and `PostInvocation` (tailed incrementally from `transcriptPath`)
- Live tool activity on `PostToolUse`: **Read N: files**, **Edit N: files**, **Ran: command**, checklist steps, subagents, and tool errors, plus compact `R`/`E`/`C` counters in the header
- **NEEDS YOU** (orange, with a chime, plus the question on 3-line panels) when Antigravity calls `ask_question`
- **DONE** with turn duration and action counts (green, with a ding), **CANCELED** (slate), or **ERROR** (red, with a bell) on `Stop`, automatically clearing after 30s if nothing else draws

Lines that fit stay static; any overflowing line scrolls **once** (`scroll: 1`) and then rests left-aligned with the right side clipped—no line ever scrolls continuously. The hook never blocks Antigravity: it gives up on each request to markee after 2 seconds, always writes valid hook JSON to stdout, and always exits 0.

Add this to `~/.gemini/config/hooks.json` (global) or `.agents/hooks.json` (project-specific), using the full path to `markee` if it isn't on the agent's `PATH` (on macOS with `Markee.app`, replace each `markee antigravity-hook` with `/Applications/Markee.app/Contents/MacOS/markee antigravity-hook`):

```json
{
  "markee": {
    "SessionStart": [
      {"type": "command", "command": "markee antigravity-hook"}
    ],
    "PreInvocation": [
      {"type": "command", "command": "markee antigravity-hook"}
    ],
    "PreToolUse": [
      {
        "matcher": "ask_question",
        "hooks": [
          {"type": "command", "command": "markee antigravity-hook"}
        ]
      }
    ],
    "PostToolUse": [
      {
        "matcher": "*",
        "hooks": [
          {"type": "command", "command": "markee antigravity-hook"}
        ]
      }
    ],
    "PostInvocation": [
      {"type": "command", "command": "markee antigravity-hook"}
    ],
    "Stop": [
      {"type": "command", "command": "markee antigravity-hook"}
    ]
  }
}
```

Keep the `PreToolUse` matcher set to `ask_question`. For `PreToolUse` the hook answers `{"decision": "allow"}` only for `ask_question` and `{"decision": "ask"}` for any other tool, so a `"*"` matcher would make Antigravity ask for permission before every tool call. On `Stop` it answers `{"decision": "allow"}`, and on every other event `{}`.

Try it without Antigravity:

```bash
echo '{"hookEventName":"PostToolUse","cwd":"/src/myapp","conversationId":"t","toolCall":{"name":"edit_file","args":{"Path":"/src/myapp/main.c"}}}' | markee antigravity-hook
```

Add `--mute` for silent updates, `--label <name>` (or `MARKEE_LABEL` / `config.ini` `label`) to prefix the header with the computer name (`LABEL:PROJECT`), `--discover` (or `MARKEE_HOST=auto`) to auto-discover a LAN display broadcast with `markee --advertise`, `--speed <px/s>` to tune the single-pass scroll speed, `--max-chars <n>` to cap long lines, or `--clear-after <sec>` to change the `Stop` auto-clear delay (default `30`, `0` disables). Run `markee antigravity-hook --help` for every option.

## Status and alerts

### skills/markee-status

An Agent Skill ([`SKILL.md`](../examples/skills/markee-status/SKILL.md) + [`update_status.py`](../examples/skills/markee-status/scripts/update_status.py)) that teaches AI coding agents (Google Antigravity, Claude Code, Codex, etc.) to narrate their progress on the display while working: it queries `GET /info` to adapt between 2-line (`72×16`) and 3-line (`80×24`+) layouts, showing the active Git branch on row 1 and a short phase or commit summary below (word-wrapped or split with `--detail` on taller panels), with state icons (`working`, `testing`, `commit`, `waiting`, `done`, `error`), an optional progress bar, single-pass scrolling (`scroll: 1`) that rests left-aligned, and gentle chimes.

Install globally or per project by copying (or symlinking) the folder into your agent's skills directory:

```bash
# Google Antigravity (global or project-specific .agents/skills/)
cp -R examples/skills/markee-status ~/.gemini/config/skills/

# Claude Code (global or project-specific .claude/skills/)
cp -R examples/skills/markee-status ~/.claude/skills/
```

Try the bundled helper script directly:

```bash
python3 examples/skills/markee-status/scripts/update_status.py "Fixing HTTP parser" --progress 40
python3 examples/skills/markee-status/scripts/update_status.py "Commit: add flipdot" --state commit --progress 90
python3 examples/skills/markee-status/scripts/update_status.py "Tests pass" --state done
```

### run.py

![run.py: spinner, MAKE TEST, 0:02](examples/run.png)

Wraps any command. While it runs, the display shows a spinner, the command and the elapsed time; when it ends, a green check with **OK** or a red cross with **FAIL**, the total time, and a chime or bell. Output still goes to your terminal and `run.py` exits with the command's exit code, so it drops into scripts and Makefiles. If markee isn't running, the command runs anyway.

```bash
python3 examples/run.py -- make test
python3 examples/run.py --label DEPLOY -- ./deploy.sh production
python3 examples/run.py --mute -- cargo build --release
```

### git_watch.lua

![git_watch.lua: check mark, branch name, PASS 0.0S](examples/git_watch.png)

Built-in Lua applet ([`examples/lua/git_watch.lua`](../examples/lua/git_watch.lua)). Watches a local Git repository (`--repo` / `git_repo`) or GitHub Actions runs (`--github owner/repo` / `git_github`), with pass/fail notifications.

```bash
markee run git_watch --repo /path/to/repo
markee run git_watch --github owner/repo
```

### pr_watch.lua

![pr_watch.lua: PR title, MERGED, all checks green](examples/pr_watch.png)

Built-in Lua applet ([`examples/lua/pr_watch.lua`](../examples/lua/pr_watch.lua)). Follows a GitHub pull request through the `gh` CLI: title, review state, CI summary, and one strip segment per check (green pass, red fail, amber running). Needs `gh auth login`.

```bash
markee run pr_watch --repo owner/repo --pr 42
```

### uptime.lua

![uptime.lua: check mark, 3/3 UP, AVG 47MS, three green segments](examples/uptime.png)

Built-in Lua applet ([`examples/lua/uptime.lua`](../examples/lua/uptime.lua)). Checks HTTP/HTTPS URLs and TCP `host:port` targets every 30 seconds, showing up counts, latency or down names, a per-target strip, and notifications on changes.

```bash
markee run uptime --targets "SITE=https://example.com,DB=db.internal:5432,SSH=10.0.0.5:22"
```

### log_watch.lua

![log_watch.lua: bell, APP.LOG, match count and time of the last match](examples/log_watch.png)

Built-in Lua applet ([`examples/lua/log_watch.lua`](../examples/lua/log_watch.lua)). Follows a log file (survives rotation and truncation) and flashes matching lines as scrolling red notifications with a bell.

```bash
markee run log_watch --path /var/log/system.log
markee run log_watch --path app.log --match "deploy"
```

### notify_bridge.py

![notify_bridge.py: a "Build OK" banner with a cyan border](examples/notify_bridge.png)

Linux only. Mirrors the desktop notifications other apps send (`notify-send`, browsers, chat and build tools) onto the display as transient banners, while your notification daemon keeps showing them as usual. It watches the session bus with `busctl --user monitor` (systemd), so it needs no D-Bus bindings. Critical notifications get a red border, twice the `--ttl` and a chime (`--critical-sound`); low-urgency ones are gray; long text scrolls. Volume/brightness OSD popups and notifications marked transient are skipped. `--ignore`/`--only` filter by app name, and `--dry-run` prints the banners instead of sending them.

```bash
python3 examples/notify_bridge.py
python3 examples/notify_bridge.py --ignore Spotify --min-urgency normal --format "{app}: {summary}"
```

To run it at login, save this as `~/.config/systemd/user/markee-notify-bridge.service` (adjust the path) and run `systemctl --user enable --now markee-notify-bridge`:

```ini
[Unit]
Description=Mirror desktop notifications onto markee
After=graphical-session.target
PartOf=graphical-session.target

[Service]
ExecStart=/usr/bin/python3 %h/dev/markee/examples/notify_bridge.py
Restart=on-failure

[Install]
WantedBy=graphical-session.target
```

### mcp_server.py

![mcp_server.py: markee_say with a check icon and TESTS PASS](examples/mcp_server.png)

A stdio [Model Context Protocol](https://modelcontextprotocol.io) server that lets AI agents use the display through the tools `markee_say`, `markee_notify`, `markee_progress`, `markee_draw`, `markee_timer`, `markee_clock`, `markee_alert`, `markee_clear` and `markee_info`. Register it with your MCP client (see the [README](../README.md#built-in-lua-applets-multi-language-clients--bridges)), or try it by hand:

```bash
printf '%s\n' '{"jsonrpc":"2.0","id":1,"method":"initialize","params":{}}' \
  '{"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"markee_say","arguments":{"text":"TESTS PASS","color":"green","icon":"check"}}}' \
  | python3 examples/mcp_server.py
```

---

## Everyday info

### clock.lua

![clock.lua: red seven-segment 2:58 with the PM dot](examples/led_clock.png)

Built-in Lua applet ([`examples/lua/clock.lua`](../examples/lua/clock.lua)). A seven-segment LED alarm clock with faint unlit segments, a blinking colon, and a PM dot in 12-hour mode. Click the display or press `Space`/`Enter` to cycle colors (red, green, amber, blue, white).

```bash
markee run clock
markee run clock --24h
```

### weather.lua

![weather.lua: cloud, 10C, CLOUDY, 12-hour temperature line and rain bars](examples/weather.png)

Built-in Lua applet ([`examples/lua/weather.lua`](../examples/lua/weather.lua)). Current conditions from [Open-Meteo](https://open-meteo.com) (free, no API key) with a condition picture, color-ramped temperature, 12-hour temperature sparkline, and rain-chance bars.

```bash
markee run weather --city London
markee run weather --city "San Francisco" --units f
```

### sky.lua

![sky.lua: waning moon, sunrise and sunset times, day length, daylight bar](examples/sky.png)

Built-in Lua applet ([`examples/lua/sky.lua`](../examples/lua/sky.lua)). Today's sunrise and sunset, day length, daylight progress bar, and tonight's moon phase (falls back to geocoding `weather_city` if coordinates aren't set).

```bash
markee run sky --lat 51.48 --lon 0.0
markee run sky --lat -33.87 --lon 151.21
```

### next_meeting.lua

![next_meeting.lua: clock icon, DESIGN REVIEW, 20:53 countdown](examples/next_meeting.png)

Built-in Lua applet ([`examples/lua/next_meeting.lua`](../examples/lua/next_meeting.lua)). Reads any iCalendar (`.ics`) file or `https://`/`webcal://` URL, handles daily/weekly repeats with `EXDATE`, switches to a live countdown within the hour, flashes a 2-minute bell warning, and chimes at the start.

```bash
markee run next_meeting --ics ~/calendar.ics
markee run next_meeting --ics "https://calendar.google.com/calendar/ical/.../basic.ics"
```

### pomodoro.lua

![pomodoro.lua: flame icon, F1, 24:58 countdown with bar](examples/pomodoro.png)

Built-in Lua applet ([`examples/lua/pomodoro.lua`](../examples/lua/pomodoro.lua)). Focus/break countdowns with icons, cycle dots, color shifts, chimes/melodies, and click/`Space` to skip phases.

```bash
markee run pomodoro
```

### now_playing.lua

![now_playing.lua: track title, artist and album lines, play/pause and next buttons, progress bar](examples/now_playing.png)

Built-in Lua applet ([`examples/lua/now_playing.lua`](../examples/lua/now_playing.lua)). Shows Spotify or Apple Music on macOS (`osascript`), or MPRIS on Linux (`playerctl`), with a live progress bar and clickable play/pause and next-track controls on the right edge.

```bash
markee run now_playing
```

### sysmon.lua

![sysmon.lua: CPU 36 with sparkline, MEM 69 meter, NET](examples/sysmon.png)

Built-in Lua applet ([`examples/lua/sysmon.lua`](../examples/lua/sysmon.lua)). Live CPU sparkline, memory meter, and network throughput for macOS and Linux (sampled natively in C with zero subprocess overhead).

```bash
markee run sysmon
```

### carousel.lua

![carousel.lua: clock card](examples/carousel.png)

Built-in Lua applet ([`examples/lua/carousel.lua`](../examples/lua/carousel.lua)). Rotates through `clock`, `date`, `sys`, and optional `git`/`weather` cards; click or press `Space` to advance immediately.

```bash
markee run carousel
```

---

## Graphics and play

### plasma.lua

![plasma.lua: full-screen color plasma](examples/demo.png)

Built-in Lua applet ([`examples/lua/plasma.lua`](../examples/lua/plasma.lua)). Smooth 30 Hz 24-bit RGB plasma animation streamed as raw frames directly inside Markee.

```bash
markee run plasma
```

### life.lua

![life.lua: Conway's Game of Life with fading trails](examples/life.png)

Built-in Lua applet ([`examples/lua/life.lua`](../examples/lua/life.lua)). Conway's Game of Life on a toroidal grid with aging hues, fading trails, and loop detection. Click to sow a fresh soup.

```bash
markee run life
```

### shapes.lua

![shapes.lua: random colored rectangles and ovals](examples/shapes.png)

Built-in Lua applet ([`examples/lua/shapes.lua`](../examples/lua/shapes.lua)). Randomly placed colored rectangles, rounded rects, and ovals; click to clear.

```bash
markee run shapes
```

### jump.lua

![jump.lua: runner, a pillar ahead, score 1](examples/jump.png)

Built-in Lua applet ([`examples/lua/jump.lua`](../examples/lua/jump.lua)). One-button 30 FPS runner game with `Space`/click jump and a game-over melody.

```bash
markee run jump
```

From a script or a headless markee, press the button with `curl -X POST http://127.0.0.1:7433/events -d '{"type":"button","detail":"action"}'`.

### ops.json

![ops.json: circle, rounded square, triangle, diamond, framed oval](examples/ops.png)

A sample `/draw` op list (shapes in different colors) to copy from when writing your own.

```bash
./markee draw examples/ops.json
curl --data @examples/ops.json http://127.0.0.1:7433/draw
```
