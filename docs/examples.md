# Examples

Every script in [`examples/`](../examples) is plain Python 3 with no dependencies outside the standard library. Start markee first (`./markee`), then run any of them from the repository root. The Claude Code and Antigravity hooks are the exception: they are built into the `markee` binary (see [Built-in agent hooks](#built-in-agent-hooks)).

All scripts except `demo.py` find markee through `--url` (or the `MARKEE_URL` environment variable, or `MARKEE_HOST` + `MARKEE_PORT`; the default is `http://127.0.0.1:7433`) and take `--token` (or `MARKEE_TOKEN`) when markee runs with `--token`. They read the display size from `GET /info`, so they adapt to any `--resolution`; the layouts are designed for 72×16. Run any script with `--help` for every option.

The screenshots are 72×16 frames read back from markee with `GET /frame?format=raw`.

| | |
|---|---|
| **Agent hooks (built in)** | [markee claude-hook](#markee-claude-hook) · [markee antigravity-hook](#markee-antigravity-hook) |
| **Status and alerts** | [markee-status skill](#skillsmarkee-status) · [run](#runpy) · [git_watch](#git_watchpy) · [pr_watch](#pr_watchpy) · [uptime](#uptimepy) · [log_watch](#log_watchpy) · [notify_bridge](#notify_bridgepy) · [mcp_server](#mcp_serverpy) |
| **Everyday info** | [led_clock](#led_clockpy) · [weather](#weatherpy) · [sky](#skypy) · [next_meeting](#next_meetingpy) · [pomodoro](#pomodoropy) · [now_playing](#now_playingpy) · [sysmon](#sysmonpy) · [carousel](#carouselpy) |
| **Graphics and play** | [demo](#demopy) · [life](#lifepy) · [shapes](#shapespy) · [jump](#jumppy) · [ops.json](#opsjson) |

---

## Built-in agent hooks

`markee claude-hook` and `markee antigravity-hook` are subcommands of the `markee` binary, not Python scripts, so they start instantly and need nothing else installed. Each run reads one hook event as JSON on stdin, updates the running display, and exits.

**Install first.** Agents run hook commands themselves, so `markee` has to be installed where they can find it:

```bash
make install          # installs to ~/.local/bin (or /usr/local/bin); see "make help"
command -v markee     # check that it is on your PATH
```

Agents don't always start hooks with your interactive shell's `PATH`. If nothing shows up on the display, put the full path in the hook command (for example `/home/you/.local/bin/markee claude-hook`). The hooks are in markee releases after 1.1.1; older builds, including the packaged 1.1.1, don't have these subcommands. The hooks find the display the same way the client subcommands do (`--url` / `MARKEE_URL`, `-H`/`-p`, `MARKEE_HOST`/`MARKEE_PORT`, `config.ini`, or `--discover`). With discovery, the address found is cached in `${TMPDIR:-/tmp}/markee-mdns-cache.json` and looked up again if that display stops answering. Per-session state is kept in `${TMPDIR:-/tmp}/markee-claude-<session>.json` and `markee-antigravity-<conversation>.json`.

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

Add this to `~/.claude/settings.json` (or a project's `.claude/settings.json`), using the full path to `markee` if it isn't on the agent's `PATH`:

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

[`examples/claude_hook.py`](../examples/claude_hook.py) is the original Python version, kept as a reference. It takes the same events and options (`python3 /path/to/markee/examples/claude_hook.py`).

### markee antigravity-hook

![markee antigravity-hook: lightning bolt, MYAPP, WORKING](examples/antigravity_hook.png)

A [Google Antigravity hook](https://antigravity.google/docs/hooks) that streams live agent activity to your display (alias `markee antigravity-hooks`). It queries `GET /info` on each update to adapt to the panel size (2 lines at height `16`, 3 lines at height `24+`), showing:

- **READY** (blue) on `SessionStart`
- **Thinking** with elapsed time and the latest thought or progress note on `PreInvocation` and `PostInvocation` (tailed incrementally from `transcriptPath`)
- Live tool activity on `PostToolUse`: **Read N: files**, **Edit N: files**, **Ran: command**, checklist steps, subagents, and tool errors, plus compact `R`/`E`/`C` counters in the header
- **NEEDS YOU** (orange, with a chime, plus the question on 3-line panels) when Antigravity calls `ask_question`
- **DONE** with turn duration and action counts (green, with a ding), **CANCELED** (slate), or **ERROR** (red, with a bell) on `Stop`, automatically clearing after 30s if nothing else draws

Lines that fit stay static; any overflowing line scrolls **once** (`scroll: 1`) and then rests left-aligned with the right side clipped—no line ever scrolls continuously. The hook never blocks Antigravity: it gives up on each request to markee after 2 seconds, always writes valid hook JSON to stdout, and always exits 0.

Add this to `~/.gemini/config/hooks.json` (global) or `.agents/hooks.json` (project-specific), using the full path to `markee` if it isn't on the agent's `PATH`:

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

[`examples/antigravity_hook.py`](../examples/antigravity_hook.py) is the original Python version, kept as a reference. It takes the same events and options (`python3 /path/to/markee/examples/antigravity_hook.py`).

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

### git_watch.py

![git_watch.py: check mark, branch name, PASS 0.0S](examples/git_watch.png)

Watches a local Git repository and reruns a test command when it changes (`--cmd`), or follows GitHub Actions runs (`--github owner/repo`), with pass/fail notifications and melodies.

```bash
python3 examples/git_watch.py --cmd "make test"
python3 examples/git_watch.py --github owner/repo
```

### pr_watch.py

![pr_watch.py: PR title, MERGED, all checks green](examples/pr_watch.png)

Follows a GitHub pull request through the `gh` CLI: title (scrolled once), review state, a CI summary, and one strip segment per check (green pass, red fail, amber running). Plays a sound when CI finishes or the PR merges. Needs `gh auth login`.

```bash
python3 examples/pr_watch.py 42
python3 examples/pr_watch.py 42 --repo owner/repo --interval 30
```

### uptime.py

![uptime.py: check mark, 3/3 UP, AVG 47MS, three green segments](examples/uptime.png)

Checks websites and services in parallel every 30 seconds. URLs are up when they answer with a status below 400; `host:port` targets are up when a TCP connection opens. The display shows how many are up, the names of the ones that are down (or the average response time), and one green or red strip segment per target. A target going down or coming back flashes a notification with a sound. Name targets with `NAME=target`.

```bash
python3 examples/uptime.py https://example.com https://github.com
python3 examples/uptime.py SITE=https://example.com DB=db.internal:5432 SSH=10.0.0.5:22
python3 examples/uptime.py --interval 60 --timeout 3 --once https://example.com   # exit 1 if anything is down
```

### log_watch.py

![log_watch.py: bell, APP.LOG, match count and time of the last match](examples/log_watch.png)

Follows a log file like `tail -F` (it survives rotation and truncation). When a new line matches, it flashes the line as a scrolling red notification and plays a bell (at most once per `--cooldown` seconds). Otherwise it shows the file name, the match count and the time of the last match. The default pattern matches error, fatal, exception and traceback in any case; `--match` takes Python regular expressions and can be repeated.

```bash
python3 examples/log_watch.py /var/log/system.log
python3 examples/log_watch.py app.log --match "deploy (finished|failed)" --match " 5[0-9][0-9] "
python3 examples/log_watch.py build.log --from-start --cooldown 30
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

A stdio [Model Context Protocol](https://modelcontextprotocol.io) server that lets AI agents use the display through the tools `markee_say`, `markee_notify`, `markee_progress`, `markee_draw`, `markee_timer`, `markee_clock`, `markee_alert`, `markee_clear` and `markee_info`. Register it with your MCP client (see the [README](../README.md#python-applets--mcp-server)), or try it by hand:

```bash
printf '%s\n' '{"jsonrpc":"2.0","id":1,"method":"initialize","params":{}}' \
  '{"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"markee_say","arguments":{"text":"TESTS PASS","color":"green","icon":"check"}}}' \
  | python3 examples/mcp_server.py
```

---

## Everyday info

### led_clock.py

![led_clock.py: red seven-segment 2:58 with the PM dot](examples/led_clock.png)

A clock as large as the display allows, drawn in a seven-segment font like an old LED alarm clock, with faint unlit segments and a colon that blinks every second. In 12-hour mode (the default) a small dot after the time means PM; no dot means AM. Click the display, press `Space` or `Enter` in the markee window, or tap the bezel to cycle the color: red, green, amber, blue, white.

```bash
python3 examples/led_clock.py
python3 examples/led_clock.py --24h --color green   # colors: red, green, amber, blue, white
```

### weather.py

![weather.py: cloud, 10C, CLOUDY, 12-hour temperature line and rain bars](examples/weather.png)

Current conditions from [Open-Meteo](https://open-meteo.com) (free, no API key): a weather picture (sun or moon by time of day), the temperature colored from blue to red, the condition, a line of the next 12 hours of temperature, and rain-chance bars beneath it. Give a place with `--city` or `--lat`/`--lon`; nothing is guessed from your IP address. Refreshes every 10 minutes and redraws only when something changes.

```bash
python3 examples/weather.py --city London
python3 examples/weather.py --city "San Francisco" --units f
python3 examples/weather.py --lat 48.86 --lon 2.35 --interval 900
```

### sky.py

![sky.py: waning moon, sunrise and sunset times, day length, daylight bar](examples/sky.png)

Today's sunrise and sunset (in your computer's time zone), the length of the day, a bar that fills as the day goes by, and the moon as it looks tonight (flipped for the southern hemisphere). Computed locally from your coordinates with the standard sunrise equation, so it needs no network beyond markee. Near the poles it shows MIDNIGHT SUN or POLAR NIGHT.

```bash
python3 examples/sky.py --lat 51.48 --lon 0.0       # Greenwich
python3 examples/sky.py --lat -33.87 --lon 151.21   # Sydney
```

### next_meeting.py

![next_meeting.py: clock icon, DESIGN REVIEW, 20:53 countdown](examples/next_meeting.png)

Your next meeting from any iCalendar (`.ics`) file or URL. More than an hour out, it shows the start time (`AT 14:30` or `TUE 09:30`). Within the hour it becomes a live countdown, red in the last five minutes, with a bell two minutes before and a chime at the start. During a meeting it counts down to the end in green. Long titles scroll. Handles time zones, cancelled events, and daily and weekly repeats with exceptions; all-day events are skipped. The calendar is re-read every 5 minutes.

```bash
python3 examples/next_meeting.py --ics ~/calendar.ics
python3 examples/next_meeting.py --ics "https://calendar.google.com/calendar/ical/.../basic.ics"
```

Where to find a calendar's URL: Google Calendar, Settings › your calendar › *Secret address in iCal format*; Outlook, Settings › Calendar › Shared calendars › *Publish a calendar*; Apple Calendar, File › Export.

### pomodoro.py

![pomodoro.py: flame icon, F1, 24:58 countdown with bar](examples/pomodoro.png)

A focus timer: work and break countdowns with a progress bar, a color shift as time runs out, melodies at each change, and `Space`/bezel to skip ahead.

```bash
python3 examples/pomodoro.py --work 25 --short-break 5 --long-break 15 --cycles 4
```

### now_playing.py

![now_playing.py: track title, artist and album lines, play/pause and next buttons, progress bar](examples/now_playing.png)

The current track from Spotify or Apple Music on macOS, or `playerctl` on Linux: the song title on the top line and "Artist - Album" on the second, a progress bar tinted to the album art, and clickable play/pause and next buttons (`Space`/bezel also toggles play/pause). Text never scrolls continuously: a line too long to fit scrolls through once every 30 seconds (`--scroll-every`), and clicking it scrolls it now. `--demo` simulates a player.

```bash
python3 examples/now_playing.py
python3 examples/now_playing.py --demo
python3 examples/now_playing.py --scroll-every 20 --speed 30
```

### sysmon.py

![sysmon.py: CPU 36 with sparkline, MEM 69 meter, NET](examples/sysmon.png)

Live CPU sparkline, memory meter and network activity for macOS and Linux.

```bash
python3 examples/sysmon.py
python3 examples/sysmon.py --interval 2
```

### carousel.py

![carousel.py: clock card](examples/carousel.png)

A rotating set of status cards (`clock`, `date`, `sys`, `git`, `weather`, or your own with `--card`) with transitions between them; `Space` or a bezel tap advances.

```bash
python3 examples/carousel.py --cards clock,date,sys,git
```

---

## Graphics and play

### demo.py

![demo.py: full-screen color plasma](examples/demo.png)

A tour of the low-level API: reads `/info`, round-trips a PNG, then streams a 60 FPS plasma as raw RGB24 frames. Unlike the others it takes `--host` and `--port`.

```bash
python3 examples/demo.py --seconds 8 --save readback.png
```

### life.py

![life.py: Conway's Game of Life with fading trails](examples/life.png)

Conway's Game of Life on a wrap-around grid, streamed as whole frames with `PUT /frame.rgb` over one keep-alive connection. Live cells are colored by age, dead ones leave a fading trail, and a fresh random soup starts when the board dies out or starts repeating.

```bash
python3 examples/life.py
python3 examples/life.py --rate 30 --density 0.25 --seed 7 --seconds 60
```

### shapes.py

![shapes.py: random colored rectangles and ovals](examples/shapes.png)

Random rectangles and ovals with random fill and outline colors, added at a steady rate; the oldest is removed once the count is reached.

```bash
python3 examples/shapes.py --count 25 --rate 10   # count 1..1000, rate 1..60 per second
```

### jump.py

![jump.py: runner, a pillar ahead, score 1](examples/jump.png)

A one-button runner game. Press `Space` or `Enter` in the markee window, tap the bezel, or click the display to jump over the pillars; it speeds up as your score grows. It shows how to build something interactive: frames go out through `POST /draw` at 30 FPS on a keep-alive connection while a thread long-polls `GET /events` for presses.

```bash
python3 examples/jump.py
python3 examples/jump.py --mute
```

From a script or a headless markee, press the button with `curl -X POST http://127.0.0.1:7433/events -d '{"type":"button","detail":"action"}'`.

### ops.json

![ops.json: circle, rounded square, triangle, diamond, framed oval](examples/ops.png)

A sample `/draw` op list (shapes in different colors) to copy from when writing your own.

```bash
./markee draw examples/ops.json
curl --data @examples/ops.json http://127.0.0.1:7433/draw
```
