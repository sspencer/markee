# markee

[![CI](https://github.com/sspencer/markee/actions/workflows/ci.yml/badge.svg)](https://github.com/sspencer/markee/actions/workflows/ci.yml)
[![CodeQL](https://github.com/sspencer/markee/actions/workflows/codeql.yml/badge.svg)](https://github.com/sspencer/markee/actions/workflows/codeql.yml)
[![License: MIT](https://img.shields.io/badge/license-MIT-blue.svg)](LICENSE)

A C11 desktop simulator for a **72×16, 24-bit RGB LED matrix display** (native AppKit + Metal on macOS, [raylib](https://www.raylib.com/) on Linux), inspired by the [BUSY Bar](https://busy.app/products/busy-bar).

`markee` renders the LED panel inside a molded plastic enclosure calibrated to appear **~6.35 inches wide** on screen, refreshes at **60 Hz**, and exposes a lightweight **HTTP/1.1 API** so any script or program can draw shapes and scrolling text, push 72×16 PNGs or raw 24-bit RGB frames, trigger gentle alert chimes, and read back the current display as a PNG.

![markee running in demo mode](docs/demo.png)

## Inspiration

`markee` began as a quick software take on the [BUSY Bar](https://busy.app/products/busy-bar)—built to get a feel for how a small, glanceable desk LED bar works in practice and what's fun to drive on it.

It is an independent hobby project, not a BUSY Bar emulator. Its HTTP API is intentionally minimal and is **not compatible** with the official BUSY Bar API or [busylib](https://busy-app.github.io/busylib-py/). For the actual hardware and official SDK, see the [BUSY Bar product page](https://busy.app/products/busy-bar) and the [busylib documentation](https://busy-app.github.io/busylib-py/).

## Features

- **72×16 true-color LED matrix** — 24-bit RGB per pixel, customizable from `1×1` to `1024×1024` via `--resolution`
- **True-to-size desk rendering** — reads monitor EDID dimensions to scale the matrix to ~6.35 inches wide (overridable with `--dpi` and `--zoom`), framed in a molded off-white PC/ABS shell, smoked polycarbonate faceplate, square or circular LED dies, and soft glow halos at **60 Hz**
- **Simple HTTP/1.1 API (Keep-Alive + open CORS)** — works out of the box with `curl`, Python, browser `fetch()`, Node.js, Go, or raw sockets:
  - **Atomic drawing (`POST /draw`):** batch `clear`, `pixel`, `line`, `rect` (with corner radius), `oval`, `polygon`, bitmap `text` (3 built-in fonts + smooth 60 Hz marquee scrolling), and placed `image` sprites (PNGs and static/animated GIFs)
  - **Frame I/O (`/frame`):** upload or read back lossless `W×H` PNGs, or stream raw 24-bit RGB (`3,456` bytes at 72×16) at 60 FPS
  - **Rich drawing extras:** text alignment and a proportional font, clipped scrolling regions, 16 built-in 8×8 `icon`s, linear `gradient`s, and per-shape `alpha` blending
  - **Autonomous widgets:** `progress` bars, `sparkline`s, and server-side `clock` and `countdown` ops that keep ticking with no client attached
  - **Scene transitions & notifications:** `?transition=fade|dip|slide-left|slide-right|slide-up|slide-down|wipe|wipe-left|wipe-up|wipe-down|split|center-out|blinds|dissolve` on `/draw`, and `/notify` (or `/draw?ttl=`) to show a temporary banner and then restore the previous screen
  - **Animated GIF playback (`/animate`):** crop, contain, or stretch fit, fill color, loop count, speed, and pause/resume
  - **GIF recording (`/record`):** capture the live display to an animated GIF (also hotkey `R`)
  - **Events (`/events`):** LED clicks, bezel taps, and key presses via JSON long-polling or Server-Sent Events
  - **Pixels & panel controls:** read/set individual pixels, solid fills, clear, GUI brightness (`0–100%`), idle dimming (night mode), and a non-destructive BT.709 monochrome phosphor tint filter
  - **Optional Bearer-token auth** (`--token` / `MARKEE_TOKEN`) for exposing the API beyond localhost
- **Built-in gentle alert sounds (`/alert`)** — 3 procedurally synthesized, non-startling chimes (`ding`, `chime`, `bell`) plus custom note-sequence melodies, with volume control and overlapping playback; zero external audio files required
- **Built-in programs (`/run`)** — a native demo, big LED clock and Open-Meteo weather that markee runs itself, with no Python: from the **Run** menu (macOS menu bar, Dock, status item and the Linux tray), `markee run <name>`, or `POST /run`
- **Web Playground (`GET /ui`)** — a browser page with a live LED preview, a `/draw` JSON editor, GIF/PNG drag-and-drop, and alert buttons
- **Desktop widget modes** — always-on-top, borderless floating window, compass/coordinate placement with position persistence, and 4 enclosure color themes
- **Native desktop integration** — macOS menus, Settings window and `markee://` links; on Linux, an app-launcher entry and icon, a tray icon with a control menu, a Wayland layer-shell desktop-widget mode, `xdg-open markee://` links, single-instance launch via a per-user control socket, and systemd user units with socket activation
- **Client CLI subcommands** — `markee say`, `notify`, `gif`, `timer`, `clock`, `alert`, `draw`, `clear`, `demo`, `run`, and `info` drive a running instance without `curl`
- **INI config file** — `~/.config/markee/config.ini` sets defaults for every startup option
- **Headless mode** — run `--headless` for scripts, daemons, and CI without opening a window
- **Integrations & packaging** — zero-dependency Python applets, an MCP server for AI coding agents, a man page, Bash/Zsh/Fish completions, and macOS `.app`/Homebrew/Arch/`.deb`/tarball packaging

## Quick start

On macOS, only the Xcode Command Line Tools are needed (no external dependencies). On Linux, install `raylib` first (see [Building](#building)), then build and launch:

```bash
make run
```

In another terminal, draw a status banner and play a gentle chime:

```bash
curl -X POST http://127.0.0.1:7433/draw -d '[
  { "op": "clear" },
  { "op": "rect", "x": 0, "y": 0, "w": 72, "h": 16, "color": "orange", "radius": 3 },
  { "op": "oval", "x": 4, "y": 4, "w": 8, "h": 8, "fill": "green" },
  { "op": "text", "x": 16, "y": 4, "text": "READY", "color": "warmwhite" }
]'

curl -X POST http://127.0.0.1:7433/alert/chime
curl -o capture.png http://127.0.0.1:7433/frame
```

## Building

### Prerequisites

- A C11 compiler (`cc`, `clang`, or `gcc`) and `make`
- **macOS:** Xcode Command Line Tools only (zero external dependencies; uses native AppKit, Metal, and CoreAudio)
- **Linux:** `raylib` (5.x or 6.x) and `pkg-config`

**Install prerequisites:**

| Platform | Command |
|---|---|
| macOS | `xcode-select --install` |
| Ubuntu / Debian | `sudo apt install build-essential pkg-config libraylib-dev` |
| Arch Linux | `sudo pacman -S base-devel raylib pkgconf` |

### Make targets

| Command | Description |
|---|---|
| `make` | Build `./markee` (`-O2`) |
| `make run` | Build and launch `./markee` |
| `make test` | Build and run the C unit & socket API test suite (`./test_api`) |
| `make sanitize` | Build and run `./test_api_san` under AddressSanitizer + UndefinedBehaviorSanitizer |
| `make fuzz-smoke` | Build and run standalone ASan/UBSan fuzz harnesses for GIF, JSON, `/draw`, and HTTP parsers |
| `make fuzz` | Build native LLVM libFuzzer binaries in `build/fuzz/` (`CC=clang`) |
| `make app` | Build a native macOS `build/Markee.app` bundle (see [`packaging/README.md`](packaging/README.md)) |
| `make tarball` | Build a versioned release tarball in `build/` |
| `make debug` / `make release` | Clean rebuild with `-O0 -g` or `-O3` |
| `make install` / `make uninstall` | Install or remove the binary, man page (`man markee`), docs (`README.md`, `API.md`, `LICENSE`), Bash/Zsh/Fish completions under `~/.local` (or `/usr/local`), and native app integration (`Markee.app` under `/Applications` or `~/Applications` on macOS; on Linux, `markee.desktop` under `share/applications` and the app icon under `share/icons/hicolor`, so Markee appears in app launchers). On macOS, prompts before overwriting an existing app when run interactively (override with `PREFIX=` / `APPDIR=` / `DESTDIR=` / `FORCE=1`) |
| `make clean` / `make distclean` | Remove build artifacts (`distclean` also deletes `snapshot.png`) |
| `make help` | List all targets |

On macOS, `Makefile` builds the native AppKit + Metal backend using only Apple system frameworks. On Linux, it locates `raylib` via `pkg-config` and falls back to standard flags if unavailable. Pass `CC=clang` or `CC=gcc` to pick a specific compiler.

## Usage

```bash
./markee [options]
```

On startup, `markee` prints its bound address and main endpoints:

```text
markee (72x16, zoom=1.00x, pixels=square) API listening on http://127.0.0.1:7433
```

Quit at any time with `Ctrl+C` (`SIGINT`), `SIGTERM`, `Q`/`ESC`, or by closing the window.

### CLI options

| Flag | Description | Default |
|---|---|---|
| `-r, --resolution <WxH>` | Matrix dimensions in LEDs (`1..1024` per axis, e.g. `128x32`, `64x64`) | `72x16` |
| `-z, --zoom <factor>` | Window zoom multiplier (`0.1..10.0`) | `1.0` |
| `--square`, `--circle` | Render LEDs as squares or circles | `--square` |
| `-s, --shape <style>` | Pixel style: `square`, `circle` (see [Pixel styles](#pixel-styles)) | `square` |
| `-m, --monochrome <color>` | Start with the BT.709 monochrome tint filter on (`#rrggbb`, `0xrrggbb`, `#rgb`, or a [color name](docs/API.md#color-formats) like `amber`). Alias: `--mono` | Off |
| `-H, --host <addr>` | Bind address: IPv4, IPv6 (`::1`, `::`), or hostname (`localhost`). Without `--token` the API is unauthenticated, so keep the default loopback address unless you set a token | `127.0.0.1` |
| `-p, --port <port>` | TCP port (`0..65535`; `0` picks a free ephemeral port). Overrides `MARKEE_PORT` | `7433` (or `$MARKEE_PORT`) |
| `--token <secret>` | Require `Authorization: Bearer <secret>` (or `?token=`) on API requests. Overrides `MARKEE_TOKEN` | Off (or `$MARKEE_TOKEN`) |
| `--label <name>` | Preferred machine/sender label (`--no-label` disables). Used as a header in `markee say`/`notify`, as `LABEL:PROJECT` in the Antigravity/Claude hooks, and as the default mDNS name with `--advertise`. Overrides `MARKEE_LABEL` and `config.ini` | Off (or `$MARKEE_LABEL`) |
| `--advertise[=NAME]` | Broadcast this display on the LAN via built-in mDNS/Bonjour (`_markee._tcp.local.`). Defaults `--host` to `0.0.0.0` unless `-H`/`host` is explicitly set. Aliases: `--bonjour`, `--mdns`. `--advertise-name <name>` sets a custom name; `--no-advertise` overrides `config.ini` | Off |
| `--dpi <value>` | Override monitor logical DPI (`> 0`) if EDID physical sizing is wrong | Auto-detected (fallback `110`) |
| `--always-on-top` | Keep the GUI window floating above other windows. Alias: `--topmost`. `--no-always-on-top` overrides a config file setting | Off |
| `--borderless` | Floating widget mode: hide OS titlebar, transparent backdrop, drag enclosure to move. Alias: `--frameless`. `--no-borderless` overrides a config file setting | Off |
| `--position <pos>` | Initial window placement: 9-point compass (`nw`, `n`, `ne`, `w`, `c`, `e`, `sw`, `s`, `se` or full words `northwest`, `north`, …), edge/corner names (`top-left`, `top`, `left`, `center`, `right`, `bottom`, …), or pixel coordinates `X,Y` where negative values inset from the right/bottom edge (`-10,10`, `-0,-0`) and either axis may be `center` (`center,-20`). Alias: `--pos` (also supports `--position=<pos>` and `--pos=<pos>`) | `center` |
| `--corner <place>` | Alias for named `--position` anchors (`nw`, `n`, `ne`, `w`, `c`, `e`, `sw`, `s`, `se`, `top-left`, `left`, `right`, `bottom`, …) | `center` |
| `--case <theme>` | Enclosure color theme: `white`, `charcoal` (`black`/`dark`), `orange`, `retro` (`beige`) | `white` |
| `--idle-dim <sec>` | Automatically dim GUI brightness after `sec` seconds with no API writes or input | Off (`0`) |
| `--idle-brightness <0..100>` | Dimmed GUI brightness level used by `--idle-dim` | `20` |
| `--no-wake-on-draw` | Disable reporting OS user activity / resetting the screensaver when new draw events arrive (`--wake-on-draw` overrides `wake_on_draw = false` in `config.ini`) | On (GUI mode) |
| `--demo`, `--blank` | Start with the built-in 60 Hz demo animation, or with a blank display (`--blank` overrides `demo = true` in a config file) | `--blank` |
| `--mute` | Disable alert sound playback. Alias: `--no-audio` | Off |
| `--headless` | Run the API server without a GUI window (60 Hz demo, scrolling text, `GET /frame`, and alert audio still run) | Off |
| `--config <path>` | Load default options from an INI file (`$XDG_CONFIG_HOME/markee/config.ini` or `~/.config/markee/config.ini` auto-loaded when present; CLI flags override) | Auto |
| `--no-config` | Skip loading the default config file | Off |
| `--save-position` | Remember the GUI window's final position on exit (in `$XDG_STATE_HOME/markee/state.ini`) and reopen there | Off |
| `--layer-shell[=LAYER]` | Linux/Wayland: draw on a desktop layer surface (`background`, `bottom` (default), `top`, `overlay`) instead of a window | Off |
| `--no-tray` | Don't show the Linux tray icon. `--tray` overrides `tray = false` in a config file | Tray on |
| `-h, --help` | Show usage and keyboard shortcuts, then exit | — |

**Examples:**

```bash
./markee                             # Default 72x16 blank display (~6.35" wide)
./markee --demo                      # Launch with the built-in demo animation
./markee --circle --zoom 2           # Circular LEDs at 2x size
./markee -r 128x32 -z 0.75           # Custom 128x32 matrix at 0.75x zoom
./markee -m amber                    # Amber phosphor monochrome look
./markee --headless --mute -p 0      # Silent API-only mode on any free port (CI/scripts)
```

### Pixel styles

`--shape` (or `P` at runtime) picks what each pixel looks like. The frame and the API stay the same; only the drawing changes. **[docs/pixel-styles.md](docs/pixel-styles.md) has a screenshot of each style.**

| Style | Looks like |
|---|---|
| `square` | Square LED dies behind a smoked diffuser (default) |
| `circle` | Round LED dies behind a smoked diffuser |
| `smd` | Bare SMD chips on a black LED-wall tile: small, sharp, no glow |
| `bulb` | Large diffused round LEDs with a wide glow, like a marquee sign |
| `lcd` | Monochrome reflective LCD: dark pixels on a yellow-green backlight (colour ignored) |
| `vfd` | Vacuum-fluorescent dot matrix: teal-cyan phosphor behind a fine wire mesh (colour ignored) |
| `incandescent` | Filament bulbs in sockets, like an old scoreboard: warm colour, slow fade on and off |
| `plasma` | Neon-orange gas-plasma cells with a heavy glow and faint flicker (colour ignored) |
| `crt` | Colour CRT: aperture-grille stripes, scanline gaps, bloom and darker corners |
| `flipdot` | Electromechanical flip-dot discs, yellow on one face and black on the other, that flip when a pixel changes (colour ignored) |

### Configuration file

`markee` automatically reads `$XDG_CONFIG_HOME/markee/config.ini` (falling back to `~/.config/markee/config.ini`) on startup when the file exists. Use `--config <path>` to load a different file, or `--no-config` to skip it. [`examples/config.ini`](examples/config.ini) is a commented starter file listing every key. On macOS, **Markee → Settings…** (⌘,) opens a native settings window that edits this file in place, keeping your comments; pixel style, monochrome, case, always-on-top and save-position take effect immediately, the rest on next launch.

```ini
# ~/.config/markee/config.ini
zoom = 1.25
shape = circle
case = charcoal
always_on_top = true
borderless = true
corner = top-right
idle_dim = 300
idle_brightness = 20
save_position = true
```

Each line is `key = value`. Lines starting with `#` or `;` are comments, `[section]` headers are accepted and ignored, values may be wrapped in single or double quotes, and booleans accept `true`/`false`, `yes`/`no`, `on`/`off`, or `1`/`0`.

| Key (aliases) | Equivalent flag | Example value |
|---|---|---|
| `resolution` | `--resolution` | `128x32` |
| `zoom` | `--zoom` | `1.25` |
| `shape` (`pixel_shape`) | `--shape` | `square`, `circle`, `smd`, `bulb`, `lcd`, `vfd`, `incandescent`, `plasma`, `crt`, `flipdot` |
| `monochrome` (`mono`) | `--monochrome` | `amber`, `#00ff00`; `off`/`none` disables |
| `host` | `--host` | `127.0.0.1` |
| `port` | `--port` | `7433` |
| `token` | `--token` | `s3cret` |
| `label` | `--label` | `laptop` |
| `advertise` (`bonjour`, `mdns`) | `--advertise` | `true` or `"Desk Markee"` |
| `advertise_name` (`bonjour_name`) | `--advertise-name` | `Desk Markee` |
| `dpi` | `--dpi` | `110` |
| `always_on_top` (`topmost`) | `--always-on-top` | `true` |
| `borderless` (`frameless`) | `--borderless` | `true` |
| `position` (`pos`) | `--position` | `-10,10`, `ne`; `auto`/`none` clears it |
| `corner` | `--corner` | `top-right` |
| `case` (`case_theme`) | `--case` | `charcoal` |
| `idle_dim` | `--idle-dim` | `300` |
| `idle_brightness` | `--idle-brightness` | `20` |
| `wake_on_draw` | `--wake-on-draw` / `--no-wake-on-draw` | `true` |
| `demo` | `--demo` | `true` |
| `weather_city` | `markee run weather --city` | `Portland` |
| `weather_units` | `markee run weather --units` | `c` or `f` (default `c`) |
| `clock_24h` | `markee run clock --24h` / `--12h` | `true` (default `false`) |
| `sky_lat`, `sky_lon` | `markee run sky --lat --lon` | `45.52`, `-122.68` |
| `mute` | `--mute` | `true` |
| `headless` | `--headless` | `false` |
| `save_position` | `--save-position` | `true` |
| `tray` | `--tray` / `--no-tray` | `false` |
| `layer_shell` (`layer`) | `--layer-shell[=LAYER]` / `--no-layer-shell` | `bottom` |

With `save_position = true` (or `--save-position`), `markee` remembers the window's final position on exit in `$XDG_STATE_HOME/markee/state.ini` (falling back to `~/.local/state/markee/state.ini`; `state-<port>.ini` for a non-default port) and reopens there next time. The remembered spot wins over `position`/`corner` in `config.ini`, but not over a `--position` or `--corner` flag. Markee never rewrites `config.ini` for this. Delete the state file to go back to the configured position.

**Precedence (highest first):** CLI flags → environment variables (`MARKEE_PORT`, `MARKEE_TOKEN`) → config file → built-in defaults.

### Environment variables

| Variable | Used by | Purpose |
|---|---|---|
| `MARKEE_PORT` | Server and client subcommands | Default TCP port (`7433`) |
| `MARKEE_TOKEN` | Server and client subcommands | Bearer token to require (server) or send (client) |
| `MARKEE_LABEL` | Server, client subcommands, hooks | Preferred computer/sender label shown on shared displays |
| `MARKEE_HOST` | Client subcommands, hooks | Server address to connect to (`127.0.0.1`, or `auto` for mDNS/Bonjour LAN discovery) |
| `MARKEE_URL` | Built-in hooks and Python examples | Full base URL; overrides `MARKEE_HOST`/`MARKEE_PORT` |
| `XDG_CONFIG_HOME` | Server | Base directory for `markee/config.ini` (defaults to `~/.config`) |
| `XDG_RUNTIME_DIR` | Server and client subcommands | Directory for the [local control socket](docs/API.md#local-control-socket) `markee-<port>.sock` (falls back to `$TMPDIR` or `/tmp`) |

### Client CLI subcommands

The same binary can drive a running `markee` instance, so you don't have to write `curl` commands or JSON by hand. A subcommand never starts a display: it sends one HTTP request to the running instance and exits non-zero if it can't connect or the request fails. (The [agent hooks](#agent-hooks-claude-code--antigravity) are the exception: they always exit 0, so they never interrupt the agent.)

Each subcommand finds the display the same way the display configures itself. In order of precedence: `-H`/`--host`, `-p`/`--port`, and `--token`; then `MARKEE_HOST`, `MARKEE_PORT`, and `MARKEE_TOKEN`; then `host`, `port`, and `token` from `config.ini` (`--config <path>` picks a different file, `--no-config` skips it). A wildcard `host = 0.0.0.0` or `::` connects to loopback.

```bash
./markee say "BUILD OK!" --color green --bg "#001408" --chime
./markee say "Deploying to production..." --scroll --speed 40 --transition slide-left
./markee notify "DEPLOY DONE" --ttl 5 --border green --sound bell
./markee gif examples/cat_chase-72x16.gif --fill white --fit contain --speed 1.5
./markee timer 25m --color amber --sound chime
./markee clock --color warmwhite --format 12h
./markee alert chime --volume 75
./markee draw examples/ops.json --transition dissolve --transition-ms 800 # any /draw op list, from a file
cat examples/ops.json | ./markee draw              # ...or piped on stdin
./markee draw '[{"op":"clock"}]'                  # ...or inline JSON
./markee clear
./markee info
```

| Subcommand | What it does | Options |
|---|---|---|
| `say <text>` | Clears the display and draws centered text (`POST /draw`) | `-c`/`--color` (default `warmwhite`), `--bg` (default `black`), `--font` (default `6x8`), `--scroll`, `--speed <px/s>` (scroll speed, default `24`), `--transition fade\|dip\|slide-left\|slide-right\|slide-up\|slide-down\|wipe\|wipe-left\|wipe-up\|wipe-down\|split\|center-out\|blinds\|dissolve`, `--transition-ms 50..5000` (default `250`), `--sound <name>` or `--ding`/`--chime`/`--bell`, `--volume 0..100` |
| `notify <text>` | Shows a temporary banner, then restores the previous screen (`POST /notify`) | `--ttl <sec>` (default `5`), `-c`/`--color`, `--bg`, `--border`, `--font`, `--sound <name>` or `--ding`/`--chime`/`--bell` |
| `gif <file.gif>` | Uploads and plays a GIF, up to 1 MiB (`POST /animate`) | `--fill <color>`, `--fit crop\|contain\|stretch` (default `crop`), `--speed <x>` (default `1.0`), `--loop <n>` |
| `timer <duration>` | Starts an autonomous `countdown` widget. Durations look like `90s`, `25m`, or `1h30m` | `-c`/`--color`, `--bg`, `--font`, `--no-bar`, `--sound <name>` or `--ding`/`--chime`/`--bell` (plays when the timer finishes) |
| `clock` | Starts the autonomous `clock` widget | `-c`/`--color`, `--bg`, `--font`, `--format 24h\|24hm\|12h\|12hm` (default `24h`) |
| `alert [ding\|chime\|bell]` | Plays an alert sound (default `ding`) | `--volume 0..100` (default `100`) |
| `draw [file\|-\|json]` | Sends a raw [`/draw`](docs/API.md#post-draw) JSON op list from a file, stdin (`-`, or no argument when piped), or an inline argument starting with `[` or `{`; up to 1 MiB (`POST /draw`) | `--transition fade\|dip\|slide-left\|slide-right\|slide-up\|slide-down\|wipe\|wipe-left\|wipe-up\|wipe-down\|split\|center-out\|blinds\|dissolve`, `--transition-ms 50..5000` (default `250`) |
| `clear` | Clears the display | — |
| `demo [on\|off]` | Starts (default) or stops the built-in demo animation (`POST /demo`) | — |
| `run [app]` | Runs a [built-in Lua program](docs/API.md#post-run) (`demo`, `clock`, `weather`, `life`, `shapes`, `jump`, `pomodoro`, `sky`) or a user script in `~/.config/markee/scripts/` (`POST /run`). With no name, prints available apps and the one running (`GET /run`) | `--city <name>`, `--units c\|f`, `--24h`/`--12h`, `--lat <deg>`, `--lon <deg>` |
| `info` | Prints the `GET /info` JSON | — |
| `discover` | Finds mDNS/Bonjour `_markee._tcp.local.` displays on the LAN | `--timeout <ms>` (default `1200`), `--json` |
| `claude-hook` | Built-in Claude Code lifecycle hook (reads hook JSON from stdin, always exits 0; alias `claude-hooks`) | `--url <url>`, `--mute`, `--speed <px/s>` (default `26`), `--max-chars <n>` (default `140`), `--clear-after <sec>` (default `30`, `0` disables) |
| `antigravity-hook` | Built-in Google Antigravity lifecycle hook (reads hook JSON from stdin, writes hook JSON response to stdout, always exits 0; alias `antigravity-hooks`) | `--url <url>`, `--mute`, `--speed <px/s>` (default `26`), `--max-chars <n>` (default `140`), `--clear-after <sec>` (default `30`, `0` disables) |

All client subcommands also accept `--discover[=NAME]` (or `MARKEE_HOST=auto` / `host = auto` in `config.ini`) to resolve a LAN display automatically without hardcoding its IP address. Discovery stops as soon as a matching display answers, so it adds almost no delay; it waits the full `--timeout` only when no display matches. (`markee discover` always waits the full timeout, so that it can list every display.)

### Agent hooks (Claude Code & Antigravity)

`markee claude-hook` and `markee antigravity-hook` turn the display into a live status panel for an AI coding agent: the project name, the files it reads and edits, the commands it runs, its latest thinking, **NEEDS YOU** with a chime when it wants input, and **DONE** with the turn's duration. They are built into the binary, so there is no Python to install. Each run reads one hook event as JSON on stdin and exits 0 even when the display isn't running.

1. **Install markee** so the agent can run it: `make install` (then check with `command -v markee`). Agents don't always start hooks with your shell's `PATH`, so if nothing appears, use the full path in the hook command, e.g. `/home/you/.local/bin/markee claude-hook`. The hooks are in markee releases after 1.1.1; the packaged 1.1.1 and earlier don't have them.
2. **Register the hook** with your agent:
   - **Claude Code:** add `markee claude-hook` as a `command` hook for `SessionStart`, `UserPromptSubmit`, `PreToolUse` (matcher `AskUserQuestion`), `PostToolUse`, `PostToolUseFailure`, `Notification` and `Stop` in `~/.claude/settings.json` (or a project's `.claude/settings.json`).
   - **Google Antigravity:** add `markee antigravity-hook` for `SessionStart`, `PreInvocation`, `PreToolUse` (matcher `ask_question` only), `PostToolUse`, `PostInvocation` and `Stop` in `~/.gemini/config/hooks.json` (or a project's `.agents/hooks.json`).

   The full JSON to paste is in [docs/examples.md](docs/examples.md#built-in-agent-hooks).
3. **Try it** with markee running:

   ```bash
   echo '{"hook_event_name":"PostToolUse","cwd":"/src/myapp","session_id":"t","tool_name":"Edit","tool_input":{"file_path":"/src/myapp/main.c"}}' | markee claude-hook
   ```

The hooks find the display the same way the other client subcommands do, and also take `--url` / `MARKEE_URL`, so they can point at a display on another machine (`--discover` or `MARKEE_HOST=auto` for mDNS). `--label <name>` (or `MARKEE_LABEL`) shows `LABEL:PROJECT` on shared displays. Run `markee claude-hook --help` for every option.

### Linux tray icon

On Linux desktops with a system tray (Waybar, KDE Plasma, Quickshell, GNOME with the AppIndicator extension, …), the GUI shows a **Markee** tray icon. Its menu has Show Window, Demo Animation, a Run submenu (Demo Animation, LED Clock, Weather, Game of Life, Random Shapes, Jump Game, Pomodoro Timer, Sun & Moon), Monochrome, Keep Above Other Windows, Pixel Style and Case submenus, Brighter/Dimmer, Clear Display, Record GIF, Save Snapshot, Open Web Playground, Edit Config File, Save Display as Default and Quit. Check marks follow the live state. Left-click raises the window, middle-click toggles the demo, and scrolling over the icon changes brightness. It is a StatusNotifierItem with a `com.canonical.dbusmenu` menu, using `libdbus-1` loaded at run time, so there is no build dependency. Turn it off with `--no-tray` or `tray = false`.

### Wayland desktop widget (layer-shell)

On wlroots-style Wayland compositors (Hyprland, Sway, river, niri, KDE Plasma, …), `--layer-shell` puts the display on a layer surface instead of a window, so it sits on the desktop like a widget. It is kept out of tiling, window lists and Alt-Tab, and it stays on its output across workspaces:

```bash
markee --layer-shell --corner top-right            # on the desktop, below windows
markee --layer-shell=top --position -20,-20        # floating above windows
```

The layers are `background`, `bottom` (the default: above the wallpaper, below windows), `top` and `overlay`. Placement comes from `--corner`/`--position`, measured from the output edge, and the bar's exclusive zone is respected. The surface's namespace is `markee`, for compositor layer rules. Keep Above Other Windows (`T`, or the tray menu) switches between the bottom and top layers. Clicks on the case reach the `/events` API, while clicks on the transparent shadow pass through to the desktop. Clicking the display also gives it keyboard focus, so the keyboard shortcuts work, including `Esc`/`Q` to quit. Letter keys follow US key positions. It cannot be dragged or resized, and `--save-position` does not apply. If the session isn't Wayland or the compositor lacks `zwlr_layer_shell_v1`, markee prints a warning and opens a normal window. Set `layer_shell = bottom` in `config.ini` to make it the default.

### Keyboard shortcuts

Available when running in GUI mode:

| Key | Action |
|---|---|
| `1` / `2` / `3` | Preview the 3 built-in alert sounds (`ding`, `chime`, `bell`; keypad `1–3` also work) |
| `C` | Clear display to black |
| `D` | Toggle the built-in demo animation |
| `K` | Cycle enclosure color theme (`white` / `charcoal` / `orange` / `retro`) |
| `M` | Toggle the monochrome filter (reuses last tint color, or amber `#ffbf00`) |
| `P` | Cycle pixel style (see [Pixel styles](#pixel-styles)) |
| `R` | Start/stop animated GIF recording (saves `recording.gif` in the working directory) |
| `T` | Toggle always-on-top window mode |
| `F12` | Save current frame to `snapshot.png` in the working directory (includes monochrome filter if on) |
| `SPACE` / `ENTER` | Emit an `action` button event on `GET /events` |
| `+` (`=`) / `-` | Increase or decrease simulated brightness by 10% (keypad `+`/`-` also work) |
| `Q` / `ESC` | Quit |

Shortcuts are ignored while Ctrl, Cmd or Alt is held, so terminal keys like Ctrl-S or Cmd-C pressed while the markee window has focus do nothing. `ESC` and closing the window always quit.

Shortcut changes last until markee quits; they are not written to `config.ini`. On macOS the same actions are in the **View** and **Controls** menus, the **Run** menu starts any built-in Lua applet or user `.lua` script from `~/.config/markee/scripts/` (plus **Run Lua Script…**, **Open Scripts Folder**, and drag-and-drop `.lua` onto the window; choose an active item again to stop it), with checkmarks for the current pixel style, case, monochrome, keep-on-top and demo state. **View → Save Display as Default** (⌘S) writes the current pixel style, case, monochrome and always-on-top to `config.ini`. **Help → Markee Help** (⌘?) shows a quick guide, and the Help menu also opens the Web Playground, the API reference and the config file. When opened from `Markee.app` in Finder or the Dock, `Q` and `ESC` do nothing and ⌘Q quits, as in other Mac apps.

`Markee.app` on macOS, and the installed `markee.desktop` on Linux, register the `markee://` URL scheme (Shortcuts, Raycast, Alfred, `open`, `xdg-open`, launchers, `markee 'markee://...'`) without needing a port or auth token — e.g. `open 'markee://say?text=Build+passed&color=green'`, `open 'markee://notify?text=Done&ttl=5&sound=chime'`, `open 'markee://timer/5m'`, `open 'markee://clock'`, `open 'markee://alert/ding'`, `open 'markee://clear'`. Also supports `demo`, `brightness`, `shape`, `case`, `monochrome`, and `draw?ops=...`. See [docs/URL-SCHEME.md](docs/URL-SCHEME.md) for every action and parameter.

## HTTP API

`markee` serves an HTTP/1.1 API on `http://127.0.0.1:7433` by default, with persistent Keep-Alive connections and open CORS. Start with `--token <secret>` to require `Authorization: Bearer <secret>` on every request (see [Security note](docs/API.md#security-note)). Any write to the framebuffer automatically stops the demo animation if it is running.

**See [`docs/API.md`](docs/API.md) for the complete reference**—including every parameter, draw op, font, scrolling rule, color format, protocol limit, embedded Lua `markee.*` API, and client recipe. For standalone multi-language HTTP scripting examples (Node.js, Python, Go, and Ruby — stdlib only), see [`examples/clients/README.md`](examples/clients/README.md).

| Method | Path | Purpose |
|---|---|---|
| `GET` | [`/info`](docs/API.md#get-info) | Resolution, settings, audio readiness, frame counter |
| `GET` | [`/ui`](docs/API.md#web-playground) | Built-in Web Playground (live LED preview, `/draw` JSON editor, drag-and-drop GIF/PNG, alerts) |
| `POST` `PUT` | [`/draw`](docs/API.md#post-draw) | Atomic JSON batch of shape, `text`, `image`, `icon`, `gradient`, and widget (`progress`, `sparkline`, `clock`, `countdown`) ops (optional `?ttl=<sec>` and `?transition=<effect>`) |
| `GET` `POST` `PUT` `DELETE` | [`/notify`](docs/API.md#post-notify) | Show a temporary notification banner/batch for `ttl` seconds, then auto-restore prior screen |
| `GET` | [`/frame`](docs/API.md#get-frame) | Read displayed pixels as a PNG (`/frame.rgb` or `?format=raw` for raw RGB24) |
| `POST` `PUT` | [`/frame`](docs/API.md#post-frame) | Replace the frame with a `W×H` PNG or `W×H×3` raw RGB24 bytes (`/frame.rgb`) |
| `GET` `POST` `PUT` `DELETE` | [`/animate`](docs/API.md#animated-gifs) | Play, inspect, or stop an animated GIF (optional `?fit=`, `?fill=`, `?loop=`, `?speed=`) |
| `POST` | [`/animate/pause`, `/animate/resume`, `/animate/speed`](docs/API.md#post-animate) | Pause, resume, or change the speed of GIF playback |
| `POST` | [`/clear`](docs/API.md#delete-frame-post-clear) | Clear to black (also `DELETE /frame`) |
| `POST` | [`/fill`](docs/API.md#post-fill) | Fill the entire display with one color |
| `GET` `POST` `PUT` | [`/pixel`](docs/API.md#pixels) | Read or set a single pixel |
| `GET` `POST` `PUT` | [`/brightness`](docs/API.md#post-brightness) | Read or set GUI LED brightness (`0–100`; readback unaffected) |
| `GET` `POST` `PUT` `DELETE` | [`/idle`](docs/API.md#idle-dimming) | Read, configure, or disable idle dimming (night mode) |
| `GET` `POST` `PUT` `DELETE` | [`/monochrome`](docs/API.md#post-monochrome) | Read or toggle the non-destructive BT.709 tint filter |
| `POST` | [`/demo`](docs/API.md#post-demo) | Turn the built-in demo animation on or off |
| `GET` `POST` | [`/run`](docs/API.md#post-run) | List or run a built-in program (`demo`, `clock`, `weather`) |
| `GET` `POST` | [`/alert`](docs/API.md#alert-sounds) | List or play the 3 gentle alert sounds (`POST /alert/1`..`3` or `ding`/`chime`/`bell`) or a custom `melody` |
| `GET` `POST` | [`/events`](docs/API.md#get-events) | Poll or stream (SSE) LED clicks, bezel/key button presses, and frame updates; `POST` injects an event |
| `GET` `POST` `DELETE` | [`/record`](docs/API.md#gif-recording) | Start, inspect, or stop recording the display to an animated GIF |
| `POST` | [`/window/raise`](docs/API.md#post-windowraise) | Bring the markee window to the front |
| `POST` | [`/url`](docs/URL-SCHEME.md#post-url) | Run a [`markee://` link](docs/URL-SCHEME.md) (body or `?url=`) |

Markee also serves the same API on a per-user **local control socket**, `$XDG_RUNTIME_DIR/markee-<port>.sock` (mode `0600`, no token needed). The client subcommands use it automatically for loopback targets, and it makes markee single-instance per port: launching it again raises the running window. See [Local control socket](docs/API.md#local-control-socket).

### More `curl` examples

```bash
# Scrolling ticker (place the scrolling text op last)
curl -X POST http://127.0.0.1:7433/draw -d '[
  { "op": "clear" },
  { "op": "text", "x": 72, "y": 4, "text": "Hello from markee", "color": "amber", "scroll": true, "speed": 30 }
]'

# Solid fill & single pixel (use 0x or bare hex in URLs—clients strip "#..." fragments)
curl -X POST "http://127.0.0.1:7433/fill?color=0xf25c19"
curl -X POST "http://127.0.0.1:7433/pixel?x=12&y=8&color=0x00ffb4"

# Upload a 72x16 PNG
curl -X POST --data-binary @frame.png http://127.0.0.1:7433/frame

# Amber monochrome tint on, then off
curl -X POST http://127.0.0.1:7433/monochrome -d amber
curl -X DELETE http://127.0.0.1:7433/monochrome

# Adjust brightness, play a soft bell at 70% volume, inspect status
curl -X POST "http://127.0.0.1:7433/brightness?value=60"
curl -X POST "http://127.0.0.1:7433/alert/bell?volume=70"
curl http://127.0.0.1:7433/info
```

> **Colors:** every color endpoint accepts `0xff5500`, `ff5500`, `#ff5500`, 3-digit shorthand (`0xf50`), and named colors (`amber`, `warmwhite`, `teal`, etc.). In query strings, avoid raw `#` (use `0x`, bare hex, or `%23`). See [Color formats](docs/API.md#color-formats).

### Python applets & MCP server

Zero-dependency Python 3 integrations live in `examples/`. **[docs/examples.md](docs/examples.md) has a screenshot of each one and how to run it.**

- [`examples/demo.py`](examples/demo.py) — `/info`, PNG round-trip, and 60 FPS raw RGB24 stream (`python3 examples/demo.py --seconds 8 --save readback.png`)
- [`examples/mcp_server.py`](examples/mcp_server.py) — stdio **Model Context Protocol (MCP)** server exposing `markee_say`, `markee_notify`, `markee_progress`, `markee_draw`, `markee_timer`, `markee_clock`, `markee_alert`, `markee_clear`, and `markee_info` to AI coding agents (reads `MARKEE_URL` / `MARKEE_TOKEN`)
- [`examples/ops.json`](examples/ops.json) — sample `/draw` op list (circle, rounded square, triangle, diamond, framed oval, and a baseline in different colors) for `markee draw examples/ops.json` or `curl --data @examples/ops.json`
- [`examples/pomodoro.py`](examples/pomodoro.py) — Focus / Pomodoro timer with countdown bar, color shift, completion melodies, and `Space`/bezel skip (`python3 examples/pomodoro.py --work 25 --short-break 5`)
- [`examples/notify_bridge.py`](examples/notify_bridge.py) — Linux desktop notification mirror: shows what `notify-send`, browsers and chat apps send as urgency-styled banners, via `busctl --user monitor` (`python3 examples/notify_bridge.py --ignore Spotify`)
- [`examples/now_playing.py`](examples/now_playing.py) — Now Playing panel for macOS Spotify/Apple Music and Linux `playerctl` with the song title over an "artist - album" line, clickable play/pause and next buttons, and a progress bar tinted to the album art's highlight color; long lines scroll once every 30 seconds instead of continuously (`python3 examples/now_playing.py --demo`)
- [`examples/sysmon.py`](examples/sysmon.py) — Live CPU sparkline, memory meter, and network activity monitor for macOS & Linux (`python3 examples/sysmon.py`)
- [`examples/git_watch.py`](examples/git_watch.py) — Local Git + test runner watcher (`--cmd "make test"`) or GitHub Actions CI monitor (`--github owner/repo`) with pass/fail notifications and melodies
- [`examples/pr_watch.py`](examples/pr_watch.py) — GitHub pull request monitor via the `gh` CLI: title, review state, CI summary, and a per-check pass/fail/running strip, with a sound when CI finishes or the PR merges (`python3 examples/pr_watch.py 42`)
- [`examples/shapes.py`](examples/shapes.py) — Randomly placed rects and ovals with random fill and outline colors, added at a steady rate (`python3 examples/shapes.py --count 25 --rate 10`; count `1..1000`, rate `1..60` per second)
- [`examples/carousel.py`](examples/carousel.py) — Rotating status carousel daemon (`clock`, `date`, `sys`, `git`, `weather`, custom `--card` slides) with smooth transitions and `Space`/bezel advance (`python3 examples/carousel.py --cards clock,date,sys,git`)
- [`examples/led_clock.py`](examples/led_clock.py) — Big seven-segment LED alarm-clock face with a blinking colon and a PM dot; click to cycle red, green, amber, blue and white (`python3 examples/led_clock.py --24h --color amber`)
- [`examples/weather.py`](examples/weather.py) — Current conditions, temperature, a 12-hour temperature line and rain chances from Open-Meteo, no API key (`python3 examples/weather.py --city London`)
- [`examples/sky.py`](examples/sky.py) — Sunrise, sunset, day length, a daylight bar and the moon phase, computed locally (`python3 examples/sky.py --lat 51.48 --lon 0.0`)
- [`examples/next_meeting.py`](examples/next_meeting.py) — Next meeting from any `.ics` calendar, with a live countdown, a two-minute warning and a chime at the start (`python3 examples/next_meeting.py --ics ~/calendar.ics`)
- [`examples/claude_hook.py`](examples/claude_hook.py) — Python reference version of the built-in [`markee claude-hook`](#agent-hooks-claude-code--antigravity) Claude Code hook: queries `GET /info` for 2-line (`16px`) or 3-line (`24px+`) layouts and streams live tool activity (`Read`, `Edit`, `Ran`), thinking/narration from `transcript_path`, `NEEDS YOU`, and `DONE` (with single-pass `scroll: 1`, `--label`, and mDNS `--discover`); see [docs/examples.md](docs/examples.md#markee-claude-hook) for the `settings.json` setup
- [`examples/antigravity_hook.py`](examples/antigravity_hook.py) — Python reference version of the built-in [`markee antigravity-hook`](#agent-hooks-claude-code--antigravity) Google Antigravity hook: queries `GET /info` for 2-line (`16px`) or 3-line (`24px+`) layouts and streams live tool activity (`Read`, `Edit`, `Ran`), thought/progress summaries from `transcriptPath`, `NEEDS YOU`, and `DONE` (with single-pass `scroll: 1`, `--label`, and mDNS `--discover`); see [docs/examples.md](docs/examples.md#markee-antigravity-hook) for the `hooks.json` setup
- [`examples/run.py`](examples/run.py) — Wrap any command with a spinner, an elapsed timer and an OK/FAIL result with sound, passing its exit code through (`python3 examples/run.py -- make test`)
- [`examples/uptime.py`](examples/uptime.py) — Parallel HTTP and TCP uptime checks with an up/down strip and notifications on changes (`python3 examples/uptime.py https://example.com db.internal:5432`)
- [`examples/log_watch.py`](examples/log_watch.py) — Follow a log file like `tail -F` and flash matching lines (`python3 examples/log_watch.py app.log --match "deploy failed"`)
- [`examples/life.py`](examples/life.py) — Conway's Game of Life with fading trails, streamed with `PUT /frame.rgb` (`python3 examples/life.py --rate 30`)
- [`examples/jump.py`](examples/jump.py) — One-button runner game: `/draw` at 30 FPS plus `/events` long-polling for presses (`python3 examples/jump.py`)

Every applet except `demo.py` takes `--url` and `--token`, or reads `MARKEE_URL` (or `MARKEE_HOST` + `MARKEE_PORT`) and `MARKEE_TOKEN`; `demo.py` takes `--host` and `--port`. Each applet reads the display size from `GET /info` at startup (the MCP server checks it on every call) and lays itself out to fit, so it works at any `--resolution`. The layouts are designed around 72×16, and very small displays will crop content. Run any script with `--help` for its full options. Sample 72×16 and 16×16 GIFs for `/animate` and `markee gif` are in `examples/*.gif`.

To register the MCP server with an MCP client such as Claude Desktop or Cursor:

```json
{
  "mcpServers": {
    "markee": {
      "command": "python3",
      "args": ["/path/to/markee/examples/mcp_server.py"],
      "env": { "MARKEE_URL": "http://127.0.0.1:7433" }
    }
  }
}
```

Minimal stdlib-only PNG upload and readback:

```python
import urllib.request

with open("frame.png", "rb") as f:
    req = urllib.request.Request(
        "http://127.0.0.1:7433/frame",
        data=f.read(),
        headers={"Content-Type": "image/png"},
        method="POST",
    )
    urllib.request.urlopen(req)

png_bytes = urllib.request.urlopen("http://127.0.0.1:7433/frame").read()
with open("screen.png", "wb") as f:
    f.write(png_bytes)
```

## Testing

```bash
make test
```

Builds and runs `./test_api` with no GUI window and silent audio. The suite covers physical layout sizing, framebuffer/PNG round-trips, BT.709 monochrome filtering, unified color parsing, synthesized alert PCM quality, the GIF decoder, INI config parsing, and live socket integration tests over an ephemeral localhost port (Keep-Alive, raw RGB24, custom resolutions, atomic `/draw` and the `image` op, widgets, `/notify` TTLs, `/animate`, `/events`, `/alert`, and HTTP error handling).

```bash
make sanitize     # same suite under AddressSanitizer + UndefinedBehaviorSanitizer
make fuzz-smoke   # standalone fuzz harnesses for the GIF, JSON, /draw, and HTTP parsers
```

GitHub Actions runs on every push and pull request:

- **CI** (`.github/workflows/ci.yml`): build with `-Werror`, `./test_api`, `make sanitize`, and `make fuzz-smoke` on macOS (clang, zero external dependencies) and Ubuntu (gcc and clang). Ubuntu ships no raylib package, so `.github/scripts/install-raylib.sh` builds it from source for the Linux GUI backend. Also byte-compiles the Python examples, syntax-checks the shell completions, and runs ShellCheck on the packaging scripts.
- **CodeQL** (`.github/workflows/codeql.yml`): C and Python security analysis, also run weekly.
- **Release** (`.github/workflows/release.yml`): pushing a `v*` tag builds tarballs for macOS arm64 (native AppKit + Metal, system frameworks only) and Linux x86_64 / aarch64 (with raylib linked statically), then publishes them with `SHA256SUMS` to a GitHub Release.

To cut a release: `git tag v1.2.0 && git push origin v1.2.0`.

## Project structure

```text
markee/
├── .github/
│   ├── workflows/
│   │   ├── ci.yml       # macOS + Linux CI (strict -Werror, tests, ASan/UBSan, fuzz smoke)
│   │   ├── codeql.yml   # CodeQL static analysis (C, Python)
│   │   └── release.yml  # Tag-triggered release tarballs → GitHub Releases
│   ├── scripts/
│   │   └── install-raylib.sh  # Build raylib from source on Ubuntu
│   ├── ISSUE_TEMPLATE/  # Bug report / feature request forms
│   ├── pull_request_template.md
│   └── dependabot.yml   # Weekly GitHub Actions version bumps
├── Makefile             # Build, test, sanitize, fuzz-smoke, app, tarball, install (`make help`)
├── README.md            # Overview, build, config, and CLI usage
├── completions/
│   ├── markee.bash      # Bash tab completion
│   ├── _markee          # Zsh tab completion
│   └── markee.fish      # Fish tab completion
├── docs/
│   ├── API.md           # Complete HTTP API reference and recipes
│   ├── examples.md      # Screenshot and usage of every example
│   ├── examples/        # Example screenshots for examples.md
│   ├── pixel-styles.md  # Screenshot of each pixel style
│   ├── pixel-styles/    # Pixel style screenshots for pixel-styles.md
│   ├── markee.1         # Manual page (`man markee`)
│   └── demo.png         # Screenshot of markee running in --demo mode
├── include/
│   ├── appq.h           # Thread-safe queue of main-thread actions (window, markee:// URLs, tray)
│   ├── audio.h          # Procedural alert sound & custom melody synthesizer (miniaudio)
│   ├── canvas.h         # 11-primitive 2D drawing backend interface (Metal on macOS, raylib on Linux)
│   ├── cli.h            # Built-in client subcommands (say, notify, gif, timer, clock, ...)
│   ├── config.h         # Display defaults and HTTP limits (72x16, 6.35", 60 Hz)
│   ├── display.h        # Thread-safe framebuffer, PNG/GIF I/O, widgets, transitions, events, recording
│   ├── draw.h           # Color parsing, bitmap/proportional fonts, icons, gradients, /draw executor
│   ├── gif.h            # Strict GIF87a/89a decoder & animated GIF89a encoder
│   ├── hooks.h          # Built-in Claude Code & Antigravity lifecycle hooks
│   ├── ini.h            # ~/.config/markee/config.ini parser and window position persistence
│   ├── ipc.h            # Per-user local control socket (single instance, token-free local CLI)
│   ├── json.h           # Minimal recursive-descent JSON parser
│   ├── macos_ui.h       # Native macOS menus, Settings window, menu bar extra, Services, AppleScript, Dock
│   ├── mdns.h           # Zero-dependency mDNS/Bonjour (_markee._tcp.local.) broadcast & discovery
│   ├── platform_win.h   # Platform window, input, timing, and offscreen target abstraction
│   ├── png_codec.h      # Standalone PNG decode/encode wrapper (stb_image / stb_image_write)
│   ├── renderer.h       # Monitor DPI sizing, case themes, borderless drag, LED renderer
│   ├── server.h         # Embedded POSIX TCP/HTTP server (Keep-Alive, SSE, Bearer auth)
│   ├── wlayer.h         # Wayland layer-shell surface (dlopen'd libwayland-client, wl_shm buffers)
│   ├── tray.h           # Linux tray icon (StatusNotifierItem + dbusmenu over dlopen'd libdbus)
│   └── webui.h          # Built-in single-page Web Playground (GET /ui)
├── src/                 # Corresponding C11/ObjC implementations + platform backends + main.c
├── third_party/         # Vendored single-header stb_image, stb_image_write, and miniaudio
├── examples/
│   ├── demo.py          # /info, PNG round-trip, and 60 FPS raw RGB24 stream
│   ├── mcp_server.py    # Zero-dependency stdio MCP server for AI coding agents
│   ├── pomodoro.py      # Focus / Pomodoro timer with bezel skip and melodies
│   ├── notify_bridge.py # Linux desktop notifications mirrored as banners (busctl monitor)
│   ├── now_playing.py   # macOS Spotify/Apple Music & Linux playerctl panel
│   ├── sysmon.py        # Live CPU sparkline, memory meter, and network monitor
│   ├── git_watch.py     # Local Git/test runner & GitHub Actions CI watcher
│   ├── pr_watch.py      # GitHub pull request monitor via the gh CLI
│   ├── shapes.py        # Random colored rects and ovals
│   ├── carousel.py      # Rotating status carousel daemon with transitions
│   ├── led_clock.py     # Seven-segment LED alarm clock, click to change color
│   ├── weather.py       # Open-Meteo weather with temperature trend
│   ├── sky.py           # Sunrise, sunset, day length, and moon phase
│   ├── next_meeting.py  # Next meeting countdown from an .ics calendar
│   ├── claude_hook.py   # Claude Code hook status display
│   ├── antigravity_hook.py # Google Antigravity hook status display
│   ├── skills/markee-status/ # Agent skill (SKILL.md + helper) for live AI progress updates
│   ├── run.py           # Command wrapper with spinner, timer, and result
│   ├── uptime.py        # HTTP/TCP uptime monitor
│   ├── log_watch.py     # tail -F a log and flash matching lines
│   ├── life.py          # Game of Life streamed as raw RGB frames
│   ├── jump.py          # One-button runner game
│   └── *.gif            # Sample 72x16 and 16x16 GIFs for /animate
├── packaging/
│   ├── README.md        # Packaging & distribution guide
│   ├── build-macos-app.sh # Native macOS Markee.app bundle builder
│   ├── com.markee.display.plist # macOS LaunchAgent login item
│   ├── markee.rb        # Homebrew formula with brew services support
│   ├── build-deb.sh     # Debian/Ubuntu .deb package builder
│   ├── linux/           # Linux desktop entry, app icon (SVG + PNGs), systemd user service and socket units
│   ├── arch/            # Arch Linux PKGBUILDs (tagged release and markee-git)
│   └── build-tarball.sh # Portable release tarball builder
└── tests/
    ├── test_api.c       # Unit and live socket API integration tests (`make test`)
    └── fuzz/            # libFuzzer + standalone ASan/UBSan parser fuzzers (`make fuzz-smoke`)
```

## License

[MIT](LICENSE) © 2026 Steven Spencer
