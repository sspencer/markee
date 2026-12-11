# markee HTTP API Reference

`markee` embeds a lightweight HTTP/1.1 server alongside the simulated LED matrix. Anything that can speak HTTP or open a TCP socket—`curl`, Python's standard library, browser `fetch()`, Node.js, Go, or `nc`—can drive the display, read pixels back, and trigger alert sounds.

- **Default base URL:** `http://127.0.0.1:7433` (configurable via `--host`, `--port`, `MARKEE_PORT`, or the config file; see [CLI options](../README.md#cli-options))
- **Default resolution:** **72×16** (24-bit RGB, **3,456** raw bytes). When launched with `--resolution WxH`, PNGs must be `W×H` and raw frames must be `W × H × 3` bytes. Query [`GET /info`](#get-info) at runtime to discover the active size.
- **Optional auth, open CORS:** No authentication by default; start with `--token <secret>` to require a Bearer token (see [Security note](#security-note)). Endpoints return JSON, except binary readback (`GET /frame`, `DELETE /record`) and the `/ui` HTML page, and they allow cross-origin browser requests.

---

## Contents

- [Quick start](#quick-start)
- [Endpoint reference at a glance](#endpoint-reference-at-a-glance)
- [Core concepts](#core-concepts)
  - [Display state pipeline](#display-state-pipeline)
  - [Coordinates and raw RGB layout](#coordinates-and-raw-rgb-layout)
  - [Color formats](#color-formats)
- [Status](#status)
  - [GET /info](#get-info)
- [Web Playground](#web-playground)
- [Drawing](#drawing)
  - [POST /draw](#post-draw)
  - [POST /notify](#post-notify)
  - [Draw operations](#draw-operations)
  - [Fonts](#fonts)
  - [Scrolling text](#scrolling-text)
- [Frames](#frames)
  - [GET /frame](#get-frame)
  - [POST /frame](#post-frame)
  - [DELETE /frame, POST /clear](#delete-frame-post-clear)
  - [POST /fill](#post-fill)
- [Animated GIFs](#animated-gifs)
  - [POST /animate](#post-animate)
  - [GET /animate](#get-animate)
  - [DELETE /animate](#delete-animate)
- [Pixels](#pixels)
  - [GET /pixel](#get-pixel)
  - [POST /pixel](#post-pixel)
- [Display settings](#display-settings)
  - [GET /brightness](#get-brightness)
  - [POST /brightness](#post-brightness)
  - [Idle dimming](#idle-dimming)
  - [GET /monochrome](#get-monochrome)
  - [POST /monochrome](#post-monochrome)
  - [DELETE /monochrome](#delete-monochrome)
  - [POST /demo](#post-demo)
  - [GET /run](#get-run)
  - [POST /run](#post-run)
- [Alert sounds](#alert-sounds)
  - [GET /alert](#get-alert)
  - [POST /alert](#post-alert)
- [Events](#events)
  - [GET /events](#get-events)
- [GIF Recording](#gif-recording)
- [Local control](#local-control)
  - [Local control socket](#local-control-socket)
  - [POST /window/raise](#post-windowraise)
- [Testing](#testing)
  - [POST /debug/tick](#post-debugtick)
- [Recipes](#recipes)
- [Protocol details and limits](#protocol-details-and-limits)
  - [Responses, errors, and CORS](#responses-errors-and-cors)
  - [Connections and resource limits](#connections-and-resource-limits)
  - [Security note](#security-note)

---

## Quick start

```bash
# 1. Check device resolution and status
curl http://127.0.0.1:7433/info

# 2. Draw a banner with text and a status indicator in one atomic request
curl -X POST http://127.0.0.1:7433/draw -d '[
  { "op": "clear" },
  { "op": "oval", "x": 3, "y": 4, "w": 8, "h": 8, "fill": "green" },
  { "op": "text", "x": 15, "y": 4, "text": "ONLINE", "color": "warmwhite" }
]'

# 3. Play a gentle chime to catch the user'\''s attention
curl -X POST http://127.0.0.1:7433/alert/chime

# 4. Capture what is currently displayed as a 72x16 PNG
curl -o capture.png http://127.0.0.1:7433/frame
```

---

## Endpoint reference at a glance

| Group | Method | Path (aliases) | Summary |
|---|---|---|---|
| **Status** | `GET` | [`/info`](#get-info) (`/`, `/api/info`) | Resolution, settings, audio readiness, frame counter |
| **Web UI** | `GET` | [`/ui`](#web-playground) (`/ui/`) | Built-in single-page browser studio (live preview, `/draw` editor, GIF/PNG dropzone, alerts) |
| **Drawing** | `POST` `PUT` | [`/draw`](#post-draw) (`/api/draw`) | Run an atomic JSON batch of shapes, pixels, text, and images (optional `?ttl=<sec>` or `?clear_after=<sec>`) |
| **Notify** | `GET` `POST` `PUT` `DELETE` | [`/notify`](#post-notify) (`/api/notify`) | Show a transient notification banner or draw batch for `ttl` seconds, then restore prior state |
| **Frames** | `GET` | [`/frame`](#get-frame) (`/frame.png`, `/frame.rgb`, `/api/frame`) | Read displayed pixels as a PNG or raw RGB24, or the whole rendered window (`?rendered=1`) |
| | `POST` `PUT` | [`/frame`](#post-frame) (`/frame.png`, `/frame.rgb`, `/api/frame`) | Replace the entire frame with a PNG or raw RGB24 |
| | `DELETE` | [`/frame`](#delete-frame-post-clear) (`/api/frame`) | Clear display to black |
| | `POST` | [`/clear`](#delete-frame-post-clear) | Clear display to black |
| | `POST` | [`/fill`](#post-fill) | Fill the entire display with one color |
| **GIFs** | `POST` `PUT` | [`/animate`](#post-animate) (`/api/animate`) | Play an animated (or static) GIF, center-cropped or centered to fit |
| | `GET` | [`/animate`](#get-animate) (`/api/animate`) | Check active GIF animation status and current frame |
| | `DELETE` | [`/animate`](#delete-animate) (`/api/animate`) | Stop the active GIF animation (keeps current frame on screen) |
| | `POST` | [`/animate/pause`, `/animate/resume`](#post-animate) | Freeze or resume GIF playback |
| | `POST` `PUT` | [`/animate/speed`](#post-animate) | Change GIF playback speed (`0.1..10.0`) |
| **Pixels** | `GET` | [`/pixel`](#get-pixel) | Read a single pixel |
| | `POST` `PUT` | [`/pixel`](#post-pixel) | Set a single pixel |
| **Settings** | `GET` | [`/brightness`](#get-brightness) | Read GUI brightness (`0–100`) |
| | `POST` `PUT` | [`/brightness`](#post-brightness) | Set GUI brightness (`0–100`) |
| | `GET` `POST` `PUT` `DELETE` | [`/idle`](#idle-dimming) | Configure or disable idle dimming / night mode |
| | `GET` | [`/monochrome`](#get-monochrome) (`/mono`) | Read monochrome tint filter state |
| | `POST` `PUT` | [`/monochrome`](#post-monochrome) (`/mono`) | Enable or disable the monochrome tint filter |
| | `DELETE` | [`/monochrome`](#delete-monochrome) (`/mono`) | Disable the monochrome tint filter |
| | `POST` | [`/demo`](#post-demo) | Turn the built-in demo animation on or off |
| | `GET` | [`/run`](#get-run) | List built-in programs and which one is running |
| | `POST` | [`/run`](#post-run) | Run any built-in Lua applet (`demo`, `clock`, `weather`, `life`, `shapes`, `plasma`, `jump`, `pomodoro`, `sky`, `sysmon`, `carousel`, `now_playing`, `uptime`, `next_meeting`, `git_watch`, `pr_watch`, `log_watch`) or a user Lua script |
| **Alerts** | `GET` | [`/alert`](#get-alert) (`/alerts`, `/api/alert`, `/api/alerts`) | List built-in alert sounds and audio status |
| | `POST` | [`/alert`](#post-alert), `/alert/<id\|name>` (`/api/alert`) | Play one of the 3 gentle alert sounds or a custom `melody` |
| **Events** | `GET` | [`/events`](#get-events) (`/api/events`) | Poll or stream (SSE) display click, bezel button, and frame update events |
| | `POST` | [`/events`](#get-events) (`/api/events`) | Inject a click or button event (useful for automation & headless testing) |
| **Record** | `GET` `POST` `DELETE` | [`/record`](#gif-recording) (`/api/record`) | Start, inspect, or stop recording displayed frames to an animated `image/gif` |
| **Window** | `POST` | [`/window/raise`](#post-windowraise) | Bring the markee window to the front |
| | `POST` | [`/url`](URL-SCHEME.md#post-url) | Run a `markee://` link (body or `?url=`) |
| **Testing** | `POST` | [`/debug/tick`](#post-debugtick) (`/api/debug/tick`) | Advance the `--fake-time` clock by `?ms=N` |
| **CORS** | `OPTIONS` | `*` | CORS preflight (`204 No Content`) |

---

## Core concepts

### Display state pipeline

Understanding how each layer interacts makes every endpoint predictable:

```text
  API Writes (/frame, /draw, /fill, /pixel, /clear)
        │  (also stops demo & prior scroller; increments frames_received)
        ▼
  ┌─────────────────────────┐
  │  Framebuffer (W×H RGB)  │◄── 60 Hz Demo or Scrolling Text (when active)
  └───────────┬─────────────┘
              ▼
  ┌─────────────────────────┐
  │ Monochrome Tint Filter  │  (non-destructive; applied on read)
  └──────┬──────────┬───────┘
         │          │
         ▼          ▼
    GET /frame   GUI Window ◄── Brightness (0–100%, GUI only)
    GET /pixel
```

- **Framebuffer writes** (`POST /frame`, `POST /draw`, `POST /fill`, `POST /pixel`, `DELETE /frame`, `POST /clear`):
  - Turn off the demo animation (if active).
  - Stop any active [scrolling text](#scrolling-text) (unless `/draw` defines a new scrolling `text` op).
  - Increment `frames_received` in [`GET /info`](#get-info).
- **Monochrome filter** is applied non-destructively whenever pixels are read (GUI, `GET /frame`, `GET /pixel`). The underlying RGB framebuffer keeps full color, so disabling the filter restores the original colors immediately.
- **Brightness (`0–100`)** dims only the simulated LEDs in the GUI window. Pixel readback (`GET /frame`, `GET /pixel`) is unaffected so read-modify-write loops never lose precision.
- **Other 60 Hz sources** also render into the framebuffer: [GIF playback](#animated-gifs), the `clock`/`countdown` [widgets](#clock--countdown-autonomous-widgets), and `/draw?transition=` animations. A [notification](#post-notify) (`/notify` or `/draw?ttl=`) temporarily takes over the display and restores the previous state, including any of these sources, when it expires.
- **Settings and alerts** (`/brightness`, `/idle`, `/monochrome`, `/demo`, `/alert`) do not count as framebuffer writes and do not increment `frames_received`. Playing an alert never interrupts the display, demo, or scrolling text.

### Coordinates and raw RGB layout

- Origin `(0, 0)` is the **top-left** LED; `x` increases right (`0..W-1`) and `y` increases down (`0..H-1`).
- A **raw frame** is `W × H × 3` tightly packed bytes in row-major order (top to bottom, left to right), 3 bytes per pixel (`R, G, B`), with no header, padding, or alpha channel.
- Byte offset for pixel `(x, y)`: `(y * W + x) * 3`. At `72×16`, a raw frame is **3,456 bytes**.

### Color formats

Every color-accepting endpoint (`/draw`, `/fill`, `/pixel`, `/monochrome`) and the `--monochrome` CLI flag share the same parser. All hex digits, `0x` prefixes, and color names are **case-insensitive**.

| Format | Examples | Notes |
|---|---|---|
| 6-digit hex | `ff5500`, `0xff5500`, `#ff5500` | Standard 24-bit RGB |
| 3-digit hex | `f50`, `0xf50`, `#f50` | Shorthand (`f50` expands to `ff5500`) |
| Named color | `amber`, `warmwhite`, `teal` | See palette below |
| Channel fields (`0–255`) | `?r=255&g=85&b=0`, `{"r":255,"g":85,"b":0}` | Supported by `/fill`, `/pixel`, and `/draw` |
| RGB array (`0–255`) | `[255, 85, 0]` | Supported by `/draw` |
| Clear / none | `null`, `"none"`, `"transparent"` | Suppresses stroke/fill in `/draw`; `off`/`none` disables `/monochrome` |

**Built-in color names:**

| Family | Names |
|---|---|
| Neutrals | `black`, `white`, `warmwhite` (`#fff4e0`), `silver`, `gray` / `grey` (`#808080`) |
| Warm | `red`, `crimson`, `maroon`, `coral`, `orange` (`#ff8000`), `amber` (`#ffbf00`), `gold`, `yellow`, `brown`, `olive` |
| Cool | `green` / `lime` (`#00ff00`), `darkgreen` (`#008000`), `teal`, `turquoise`, `cyan` / `aqua`, `blue`, `navy` |
| Purples & pinks | `indigo`, `purple` (`#a020f0`), `violet`, `magenta` / `fuchsia`, `pink` (`#ff69b4`) |

> **URL tip: never put a raw `#` in a query string.** Clients like `curl` and browsers treat `#` as a URL fragment and strip everything after it before sending the request, causing a `400`. In URLs, write `?color=0xff5500`, `?color=ff5500`, `?color=amber`, or URL-encoded `%23ff5500`. Inside JSON bodies, `"#ff5500"` works directly.

---

## Status

### GET /info

**Methods:** `GET` · **Aliases:** `/`, `/api/info`

Returns device capabilities and live state. Clients that support custom resolutions should query this on startup to discover `width`, `height`, and `raw_frame_bytes`.

```bash
curl http://127.0.0.1:7433/info
```

```json
{
  "name": "markee",
  "width": 72,
  "height": 16,
  "bits_per_pixel": 24,
  "raw_frame_bytes": 3456,
  "refresh_hz": 60,
  "physical_width_inches": 6.35,
  "brightness": 100,
  "monochrome": null,
  "pixel_shape": "square",
  "demo_active": false,
  "animation_active": false,
  "frames_received": 0,
  "audio_ready": true,
  "alert_sounds": 3,
  "window": {
    "window_w": 1828, "window_h": 565, "x": 590, "y": 586,
    "zoom": 2.35, "dpi": 110.0, "detected_dpi": 109.0, "borderless": true,
    "monitor_w": 3008, "monitor_h": 1692, "monitor_width_mm": 701, "window_id": 4215
  },
  "fonts": {
    "small":  { "height": 5,  "cap_height": 5, "descender": 0, "advance": 4,    "aliases": ["3x5", "4x6"] },
    "medium": { "height": 9,  "cap_height": 7, "descender": 2, "advance": 6,    "aliases": ["5x7", "6x8", "default"] },
    "prop":   { "height": 9,  "cap_height": 7, "descender": 2, "advance": null, "aliases": ["proportional", "compact"] },
    "large":  { "height": 11, "cap_height": 9, "descender": 2, "advance": 9,    "aliases": ["8x11", "8x8", "bold"] }
  }
}
```

| Field | Type | Description |
|---|---|---|
| `name` | string | Always `"markee"` |
| `width`, `height` | int | Active LED matrix dimensions |
| `bits_per_pixel` | int | Always `24` |
| `raw_frame_bytes` | int | Exact raw RGB payload size (`width × height × 3`) |
| `refresh_hz` | int | Refresh rate (`60`) |
| `physical_width_inches` | number | Simulated physical width (`6.35` at 72 px wide; scales with `width` at fixed LED pitch) |
| `brightness` | int | GUI brightness (`0–100`) |
| `monochrome` | string \| null | Active tint color as `"#rrggbb"`, or `null` when off |
| `pixel_shape` | string | Active pixel style name (`square`, `circle`, `smd`, `bulb`, `lcd`, `vfd`, `incandescent`, `plasma`, `crt`, `flipdot`) |
| `demo_active` | bool | Whether the built-in demo animation is running |
| `animation_active` | bool | Whether an animated GIF uploaded via `/animate` is currently playing |
| `frames_received` | int | Count of successful framebuffer writes since startup |
| `audio_ready` | bool | Whether an audio output device is ready for alert chimes |
| `alert_sounds` | int | Number of built-in alert sounds (`3`) |
| `window` | object \| null | GUI window geometry, or `null` with `--headless`. `window_w`/`window_h`: outer window size in logical points (includes the shadow margin). `x`/`y`: window origin. `zoom`: current zoom. `dpi`: logical DPI in use (`--dpi`, detected, or the 110 default). `detected_dpi`: DPI computed from the monitor's reported size, or `null` if the OS reports none or it is outside 72–240. `borderless`: floating widget mode. `monitor_w`/`monitor_h`: logical size of the window's monitor. `monitor_width_mm`: physical width reported by the OS (`0` if unknown). `window_id`: native OS window ID (`CGWindowID` on macOS, usable with `screencapture -l <id>`), or `null` when unavailable. The monitor fields refresh about once a second |
| `fake_time_ms` | int \| null | Fake clock in milliseconds since start with `--fake-time` (see [POST /debug/tick](#post-debugtick)), else `null` |
| `fonts` | object | Built-in font metrics keyed by `small`, `medium`, `prop`, and `large`, each reporting `height` (full vertical bounding box including descenders), `cap_height`, `descender`, `advance` (`null` for proportional), and `aliases` |

---

## Web Playground

**Methods:** `GET` · **Paths:** `/ui`, `/ui/`

Serves a self-contained HTML page for trying the API in a browser: open `http://127.0.0.1:7433/ui`. It shows a live preview of the LED matrix (polled from `GET /frame?format=raw` and `GET /info`), a `/draw` JSON editor with clock, timer, and gradient presets, a GIF/PNG upload area (`/animate` and `/frame`) with pause, resume, and stop controls, brightness and monochrome controls, alert sound buttons, a `/notify` sender, and clear and demo buttons.

When the server runs with `--token`, open `http://127.0.0.1:7433/ui?token=<secret>`; the page sends that token as an `Authorization: Bearer` header on every request it makes.

---

## Drawing

### POST /draw

> From the shell, `markee draw ops.json` (or `cat ops.json | markee draw`) sends the same op list to the running display.

**Methods:** `POST`, `PUT` · **Aliases:** `/api/draw`

Executes a **JSON array** of one or more drawing operations in order, composited onto the current framebuffer.

- **Incremental by default:** the display is not cleared automatically—start the array with `{"op":"clear"}` when drawing a fresh screen.
- **Atomic:** operations run on a staged copy of the framebuffer. If any op fails validation, the server returns `400` and leaves the displayed frame unchanged.
- **Auto-clipped:** pixels, shapes, and text extending beyond the display bounds are clipped without error.
- **Array required:** a single operation must still be wrapped in an array (`[{...}]`). `Content-Type` is ignored.

```bash
curl -X POST http://127.0.0.1:7433/draw -H "Content-Type: application/json" -d '[
  { "op": "clear" },
  { "op": "rect",    "x": 0,  "y": 0, "w": 72, "h": 16, "color": "orange", "radius": 3 },
  { "op": "oval",    "x": 4,  "y": 4, "w": 8,  "h": 8,  "fill": "red" },
  { "op": "polygon", "points": [[60,12],[64,4],[68,12]], "fill": "yellow" },
  { "op": "text",    "x": 16, "y": 4, "text": "READY", "color": "warmwhite" }
]'
```

```json
{"ok":true,"ops":5}
```

**Common `400` errors:** empty body, non-array or empty array `[]`, JSON syntax error, missing `"op"`, unknown op name, invalid `"color"`/`"fill"` value, or op-specific validation errors (see below).

**Optional query parameters on `POST /draw`:**
- `?ttl=<sec>` (`0..86400`) — display the batch temporarily and automatically restore the previous display state when the timer expires.
- `?clear_after=<sec>` (`0..86400`, `0` disables) — clear the display to black (and stop any active scroll, widget, GIF, or transition) after `<sec>` seconds unless another framebuffer write (`/draw`, `/notify`, `/frame`, `/fill`, `/pixel`, `/clear`, `/animate`, or `/demo` on) occurs first. Cannot be combined with `?ttl=`. When active, the response includes `"clear_after_sec"`.
- `?transition=<fade|dip|slide-left|slide-right|slide-up|slide-down|wipe|wipe-left|wipe-up|wipe-down|split|center-out|blinds|dissolve>&transition_ms=<50..5000>` — animate the switch from the previous frame to the new frame (default `250` ms). Effects:
  - `fade` (alias `crossfade`): crossfade; `dip` (alias `dip-black`): fade out to black, then fade the new frame in.
  - `slide-left|right|up|down` (alias `slide` = `slide-left`): the new frame pushes the old one off in that direction (eased).
  - `wipe` (alias `wipe-right`), `wipe-left`, `wipe-up`, `wipe-down`: a hard edge sweeps across in that direction.
  - `split`: two edges open from the vertical center line out to the left and right edges.
  - `center-out` (alias `iris`): an ellipse grows from the center until it covers the corners.
  - `blinds`: every 8-column strip opens left to right at once, like shutters.
  - `dissolve`: pixels switch to the new frame in a fixed pseudo-random order.

### POST /notify

**Methods:** `GET`, `POST`, `PUT`, `DELETE` · **Alias:** `/api/notify`

Displays a temporary notification for `ttl` seconds (default `5`), then automatically restores whatever was previously on screen (static pixels, demo mode, scrolling text, or animated GIFs).

Accepts either:
- A JSON object (`text`, `color`, `bg`, `border`, `font`, `ttl`, `scroll`, `speed`, `sound`, `volume`); `text` is at most 255 bytes (longer returns `400`),
- A plain-text body or query parameters (`?text=...&color=...&ttl=...&sound=chime`), or
- A `/draw` JSON array (`POST /notify?ttl=5 -d '[...]'`).

```bash
curl -X POST http://127.0.0.1:7433/notify \
  -d '{"text":"BUILD OK!","color":"warmwhite","bg":"#001808","border":"green","ttl":5,"sound":"chime"}'

# Check remaining time or dismiss early
curl http://127.0.0.1:7433/notify
curl -X DELETE http://127.0.0.1:7433/notify
```

### Draw operations

Every operation is a JSON object with a case-insensitive `"op"` field. Numeric coordinates and sizes are rounded to the nearest integer; omitted or non-numeric optional fields fall back to their defaults (typically `0`).

#### Stroke and fill rules

Drawing ops accept color through three fields:

| Field | Role |
|---|---|
| `color` | Stroke / foreground color: 1-px outline for `rect`/`oval`/`polygon`, or drawing color for `pixel`/`line`/`text` |
| `fill` | Interior fill color. `true` reuses `color` (or `white` if unset); `false`, `null`, or `"none"` disables fill |
| `r`, `g`, `b` | Fallback stroke color (`0–255`), used **only** when neither `color` nor `fill` is provided |

When **no color fields at all** are provided:

| Operation | Default behavior |
|---|---|
| `clear` | Fills with `black` |
| `pixel`, `line`, `text` | Draws in `white` (uses `fill` if only `fill` is given; for `pixel`, `"color":"none"`/`null` draws nothing) |
| `rect`, `oval`, `polygon` | Draws a `white` 1-px outline with no fill. If `fill` is given without `color`, only the fill is drawn; set `"color":"none"` or `null` to explicitly omit the outline |

#### `clear`

Fills the entire framebuffer with one color and stops any active scrolling text.

| Field | Default | Description |
|---|---|---|
| `color` (or `fill`) | `black` | Fill color |

```json
{ "op": "clear", "color": "#001020" }
```

#### `pixel`

Sets a single pixel. Out-of-bounds coordinates are silently clipped.

| Field | Default | Description |
|---|---|---|
| `x`, `y` | `0` | Pixel coordinates |
| `color` | `white` | Pixel color (`"none"` or `null` draws nothing) |

```json
{ "op": "pixel", "x": 10, "y": 5, "color": "amber" }
```

#### `line`

Draws a 1-pixel Bresenham line including both endpoints.

| Field | Default | Description |
|---|---|---|
| `x1`, `y1`, `x2`, `y2` | `0` | Start and end coordinates |
| `color` | `white` | Line color |

```json
{ "op": "line", "x1": 0, "y1": 15, "x2": 71, "y2": 0, "color": "#00ff00" }
```

#### `rect`

Draws an axis-aligned rectangle with optional rounded corners. Nothing is drawn if `w ≤ 0` or `h ≤ 0`.

| Field | Default | Description |
|---|---|---|
| `x`, `y` | `0` | Top-left corner |
| `w`, `h` | `0` | Width and height in pixels |
| `radius` | `0` | Corner radius, clamped to `min(w, h) / 2` |
| `color` | `white` (if no `fill`) | 1-px outline color |
| `fill` | none | Interior fill color |

```json
{ "op": "rect", "x": 2, "y": 2, "w": 30, "h": 12, "color": "white", "fill": "#002040", "radius": 2 }
```

#### `oval`

Draws an ellipse inscribed inside the bounding box `(x, y, w, h)`. Equal `w` and `h` draw a circle.

| Field | Default | Description |
|---|---|---|
| `x`, `y` | `0` | Top-left of bounding box |
| `w`, `h` | `0` | Bounding box width and height |
| `color` | `white` (if no `fill`) | 1-px outline color |
| `fill` | none | Interior fill color |

```json
{ "op": "oval", "x": 4, "y": 4, "w": 8, "h": 8, "fill": "red" }
```

#### `polygon`

Draws a closed polygon (automatically closing the last vertex back to the first). Interior fill uses the even-odd scanline rule.

| Field | Default | Description |
|---|---|---|
| `points` | **required** | Array of 2–256 `[x, y]` coordinate pairs (fill requires ≥ 3 points) |
| `color` | `white` (if no `fill`) | 1-px outline color |
| `fill` | none | Interior fill color |

```json
{ "op": "polygon", "points": [[60,12],[64,4],[68,12]], "fill": "yellow" }
```

**Validation errors (`400`):** fewer than 2 points, more than 256 points, or any point that is not a 2-element numeric `[x, y]` array.

#### `text`

Draws single-line bitmap text without wrapping (overflowing glyphs are clipped).

| Field | Default | Description |
|---|---|---|
| `text` | **required** | String to render; characters outside printable ASCII (`0x20–0x7E`) render as `?` |
| `x`, `y` | `0` | Top-left origin of the first glyph (or anchor when `align` is set) |
| `w` | `0` | Optional box width used with `align` (`center`/`right`) when `clip` is not set |
| `align` | `"left"` | Horizontal alignment: `"left"`, `"center"`, or `"right"` (aligns within `clip`, `[x, x+w)`, full screen if `x` omitted, or anchored at `x`) |
| `font` | `"6x8"` | Font name (see [Fonts](#fonts)) |
| `color` | `white` | Text color |
| `scroll` | `false` | `true` scrolls forever; a whole number `N` (`1..1000`) scrolls `N` passes, then the text stops left-aligned in its clip region and the overflow is cropped; `false`/`0` draws static text (see [Scrolling text](#scrolling-text)). Scrolling text is limited to 511 bytes (longer returns `400`) |
| `speed` | `24` | Scroll speed in pixels/second, `> 0` and `≤ 1000` (other values return `400`) |
| `clip` | full screen | Optional `[x, y, w, h]` clip rectangle (`w > 0, h > 0`). Confines both static and scrolling text inside the box so tickers stay clear of side icons/GIFs |

```json
{ "op": "text", "x": 16, "y": 4, "text": "READY", "font": "6x8", "color": "warmwhite" }
```

#### `image`

Draws a PNG or GIF (`GIF87a`/`GIF89a`, static or animated) placed at `(x, y)` (top-left origin), clipped to the display bounds. Up to **8** animated GIF `image` ops can run simultaneously in a `/draw` batch (static PNGs and single-frame GIFs are baked directly into the framebuffer and do not count against this limit), and they can be combined freely with shapes, text, and scrolling text.

| Field | Default | Description |
|---|---|---|
| `data` | **required** | Base64-encoded PNG or GIF bytes (optional `data:image/png;base64,` or `data:image/gif;base64,` URI prefix accepted; whitespace ignored) |
| `x`, `y` | `0` | Top-left placement on the display (may be negative; clipped to display bounds) |
| `loop` | GIF setting | **Animated GIFs only:** `0` (or `true`) = loop forever, `1` (or `false`) = play once and hold last frame, `N > 0` = play `N` times. If omitted or `null`, honors `NETSCAPE2.0` (multi-frame GIFs without `NETSCAPE2.0` loop infinitely). Safely ignored for PNGs and single-frame GIFs |
| `fill` | transparent (`none`) | Color shown beneath transparent/semi-transparent pixels inside the image's `(x, y, w, h)` rectangle (any [color format](#color-formats) including `[r,g,b]`). PNG alpha is blended smoothly over `fill` (or over existing canvas pixels when `fill` is omitted, `null`, `"none"`, or `"transparent"`) |

```json
{ "op": "image", "x": 2, "y": 2, "data": "iVBORw0KGgo...", "fill": "white" }
{ "op": "image", "x": 2, "y": 0, "data": "R0lGODlh...", "loop": 0, "fill": "white" }
```

**Validation errors (`400`):** missing/empty `data`, invalid base64, unsupported or corrupt PNG/GIF data, negative or non-integer `loop` (for GIFs), invalid `fill` color, or more than 8 animated GIF `image` ops in a single batch.

#### `progress`

Draws a horizontal progress bar.

| Field | Default | Description |
|---|---|---|
| `value` | **required** | Current value (`0.0..1.0`, or `0..100` if `value > 1` and `max` is omitted) |
| `max` | `1.0` | Maximum value |
| `x`, `y`, `w`, `h` | `0`, `H-4`, `W`, `4` | Bar bounding box |
| `color` | `#00dc5a` | Filled bar color |
| `bg` | `#181a20` | Track color (`"none"` or `null` to omit) |
| `border` | none | Optional 1-px outer border color |

#### `sparkline`

Plots a compact numeric series (`1..256` values) as a polyline (`"style": "line"`, default) or vertical bars (`"style": "bars"`).

| Field | Default | Description |
|---|---|---|
| `values` | **required** | Array of 1–256 numbers |
| `x`, `y`, `w`, `h` | `0`, `0`, `W`, `H` | Plot bounding box |
| `min`, `max` | auto | Optional Y-axis bounds (defaults to data min/max) |
| `color` | `#00dcff` | Line or bar color |
| `fill` | none | Optional area fill under the line |
| `style` | `"line"` | `"line"` or `"bars"` |

#### `clock` & `countdown` (autonomous widgets)

Live widgets that update automatically at 60 Hz without client polling.

- **`clock`:** `format` (`"24h"` `%H:%M:%S`, `"24hm"` `%H:%M`, `"12h"`, `"12hm"`), `x`, `y`, `font`, `color`, `align` (defaults to centered when `x` omitted).
- **`countdown`:** `seconds` (**required** `> 0`), `x`, `y`, `font`, `color`, `done_color` (default green), `done_text` (default `"00:00"`), `bar` (`true` draws a 2-px bottom progress bar), `bar_color`, and optional `sound` (`1..3` or `ding`/`chime`/`bell`) played automatically when the timer reaches zero (also emits a `button`/`countdown_done` event on `/events`).

```json
[
  { "op": "clear" },
  { "op": "countdown", "seconds": 1500, "color": "amber", "bar": true, "sound": "chime" }
]
```

#### `icon`

Draws one of 16 built-in 8×8 monochrome pixel icons (`check`, `cross`, `bell`, `wifi`, `flame`, `play`, `pause`, `battery`, `heart`, `star`, `clock`, `sun`, `moon`, `mail`, `bolt`, `music`) at `(x, y)` with optional integer `scale` (`1..4`, default `1`) and `color` (default `white`).

```json
{ "op": "icon", "name": "check", "x": 4, "y": 4, "color": "green", "scale": 1 }
```

#### `gradient` & shape `alpha`

Draws a horizontal (`"horizontal"`/`"h"`, default) or vertical (`"vertical"`/`"v"`) linear color gradient from `from` to `to` inside `(x, y, w, h)` (defaults to full display).

All static shape ops (`pixel`, `line`, `rect`, `oval`, `polygon`, `icon`, `gradient`) also accept an optional `"alpha"` (`0.0..1.0`, default `1.0`) for smooth compositing over underlying pixels.

```json
{ "op": "gradient", "from": "#001040", "to": "#400020", "direction": "horizontal" }
{ "op": "rect", "x": 0, "y": 0, "w": 72, "h": 16, "fill": "black", "alpha": 0.5 }
```

### Fonts

| `font` values | Glyph size | Advance | Supported characters | Fit on 72×16 |
|---|---|---|---|---|
| `"6x8"` (default), `"5x7"`, `"medium"`, `"default"`, or unknown | 5×7 | 6 px | Printable ASCII (`0x20–0x7E`) | 12 chars/line; `y: 4` centers vertically |
| `"8x8"`, `"large"`, `"bold"` | 8×8 (`dhepper/font8x8`) | 8 px | Printable ASCII (`0x20–0x7E`) | 9 chars/line; `y: 4` centers vertically |
| `"4x6"`, `"3x5"`, `"small"` | 3×5 | 4 px | `A–Z` (case-insensitive), `0–9`, space, `! . : - + /` (others blank) | 18 chars/line; two rows fit at `y: 1` and `y: 9` |
| `"prop"`, `"proportional"`, `"compact"` | variable×7 | glyph width + 1 px | Printable ASCII (`0x20–0x7E`) | Variable (~14–24 chars/line; narrow glyphs like `i`, `l`, `1`, `:` save space) |

For the fixed-width fonts, total rendered width is `strlen(text) × advance` pixels. The proportional font's width depends on the glyphs used.

### Scrolling text

Setting `"scroll": true` on a `text` op scrolls the string smoothly from right to left at `speed` px/s (60 Hz) and wraps seamlessly back in from the right edge once it leaves the left edge.

- **Background preservation:** whatever was drawn earlier in the same `/draw` batch is snapshotted as the static background behind the moving text.
- **Place the scrolling `text` op last:** ops placed after it in the same batch are drawn only on the first frame and overwritten on the next 60 Hz tick.
- **Single scroller:** only one scrolling `text` op can be active at a time. A later `text` or `clear` op in the same batch replaces or stops it; any subsequent framebuffer write (`/frame`, `/fill`, `/pixel`, `/clear`, non-scrolling `/draw`) or `POST /demo?enabled=1` stops it and leaves the current pixels in place.
- **Headless & readback:** scrolling continues at 60 Hz in `--headless` mode, and `GET /frame` captures the text at its live position.
- **Limited passes:** `"scroll": N` scrolls `N` full passes, then glides back in and stops with the text's left edge at the clip region's left edge (`x = 0` without `clip`); whatever does not fit stays cropped. One pass is one full cycle (`region width + text width` pixels), counted from the first time the text reaches that rest position.
- **Length cap:** scrolling text over 511 bytes is rejected with `400`.

```bash
curl -X POST http://127.0.0.1:7433/draw -d '[
  { "op": "clear", "color": "#100800" },
  { "op": "line", "x1": 0, "y1": 15, "x2": 71, "y2": 15, "color": "orange" },
  { "op": "text", "x": 72, "y": 4, "text": "Now playing: something good", "color": "amber", "scroll": true, "speed": 30 }
]'
```

---

## Frames

### GET /frame

**Methods:** `GET` · **Aliases:** `/frame.png`, `/frame.rgb`, `/api/frame`

Reads back the currently displayed pixels (including active demo or scrolling text position). The monochrome tint filter is applied if enabled; GUI brightness is not applied.

| Output format | How to select | `Content-Type` |
|---|---|---|
| **PNG** (default) | `GET /frame`, `GET /frame.png` | `image/png` (`W×H`, 24-bit RGB, no alpha) |
| **Raw RGB24** | `GET /frame.rgb`, `?format=raw`, `?format=rgb`, or header `Accept: application/octet-stream` | `application/octet-stream` (`W × H × 3` bytes) |
| **Rendered window** | `?rendered=1` (or `true`) | `image/png` (RGBA, window size) |

```bash
curl -o capture.png http://127.0.0.1:7433/frame
curl -o capture.rgb "http://127.0.0.1:7433/frame?format=raw"   # 3456 bytes at 72x16
curl -o window.png "http://127.0.0.1:7433/frame?rendered=1"    # 815x272 at zoom 1, 110 dpi
```

#### Rendered window (`?rendered=1`)

Returns the whole window as the GUI draws it: the enclosure (case theme), bezel, faceplate, drop shadow, and every LED in the current pixel style, with GUI brightness applied. A CPU renderer draws it, so it also works in `--headless` mode, where it uses `--shape`, `--case`, `--zoom`, `--dpi` and `--borderless` (the default DPI is 110 when `--dpi` is not set).

- With a GUI window, the image size matches `window` → `window_w` × `window_h` from [`GET /info`](#get-info). In `--borderless` mode the backdrop is transparent.
- Animated styles (`incandescent`, `flipdot`) are shown settled, as if the current frame had been on screen for a while.
- Small antialiasing differences from the Metal or raylib window are possible.
- `rendered=0` (or `false`) returns the normal `W×H` PNG.

| Status | When |
|---|---|
| `200` | PNG returned |
| `400` | `rendered` is not `1`, `0`, `true` or `false`; `rendered=1` combined with raw output (`/frame.rgb`, `?format=raw`); or the window is larger than 16,777,216 pixels |
| `500` | Out of memory or PNG encoding failed |

### POST /frame

**Methods:** `POST`, `PUT` · **Aliases:** `/frame.png`, `/frame.rgb`, `/api/frame`

Replaces the entire framebuffer from a PNG image or raw 24-bit RGB bytes.

**Payload format detection (in order):**
1. Path is `/frame.rgb` → always parsed as **raw RGB24**.
2. Body starts with the 8-byte PNG signature, `Content-Type` contains `image/png`, or path is `/frame.png` → parsed as **PNG**.
3. Body length is exactly `W × H × 3` bytes → parsed as **raw RGB24**.
4. Otherwise → `400 Bad Request`.

**PNG rules:**
- Dimensions must match the active resolution (`W×H`) exactly; markee does not scale images.
- Any PNG color type supported by `stb_image` (RGB, RGBA, grayscale, indexed palette) is accepted.
- Alpha is premultiplied/composited onto **black** (`rgb × alpha / 255`); opaque PNGs are loaded losslessly.

```bash
# Upload a 72x16 PNG
curl -X POST --data-binary @frame.png http://127.0.0.1:7433/frame

# Upload raw RGB24 (3456 bytes at 72x16)
curl -X PUT --data-binary @frame.rgb http://127.0.0.1:7433/frame.rgb
```

> Use `--data-binary` with `curl`. Using `-d` strips newlines and corrupts binary files.

```json
{"ok":true,"format":"png","width":72,"height":16}
{"ok":true,"format":"rgb24","width":72,"height":16}
```

**`400` errors:** empty body, wrong PNG dimensions (`expected 72x16 PNG, got 64x32`), corrupt/unreadable PNG data, or wrong raw byte length.

### DELETE /frame, POST /clear

**Methods:** `DELETE /frame` (alias `/api/frame`), `POST /clear`

Clears every LED to black (`#000000`). To clear to another color, use [`POST /fill`](#post-fill) or a `clear` [draw op](#clear).

```bash
curl -X POST http://127.0.0.1:7433/clear
```

```json
{"ok":true}
```

### POST /fill

**Methods:** `POST`

Fills every pixel with a single color. The color is read from the **first** source present (if that source is invalid, the request returns `400` without falling through):

| Priority | Source | Example |
|---|---|---|
| 1 | Query `color` | `?color=0xff5500`, `?color=amber` |
| 2 | Query `r`, `g`, `b` (all three) | `?r=255&g=85&b=0` |
| 3 | JSON body `"color"` | `{"color":"#ff5500"}` |
| 4 | JSON body `"r"`, `"g"`, `"b"` | `{"r":255,"g":85,"b":0}` |

```bash
curl -X POST "http://127.0.0.1:7433/fill?color=0xf25c19"
curl -X POST "http://127.0.0.1:7433/fill?color=amber"
curl -X POST http://127.0.0.1:7433/fill -d '{"r":0,"g":32,"b":64}'
```

```json
{"ok":true,"r":242,"g":92,"b":25,"hex":"#f25c19"}
```

---

## Animated GIFs

### POST /animate

**Methods:** `POST`, `PUT` · **Alias:** `/api/animate`

Decodes a GIF87a or GIF89a image (animated or static) and plays it on the LED matrix. Frame 0 is displayed immediately, and subsequent frames advance in `markee`'s 60 Hz loop using each frame's own delay time.

**Sizing (per axis, independently):**
- **Too big:** center-cropped to the display resolution (`W×H`).
- **Too small:** centered on the fill color (black by default).
- **Mixed:** e.g. a `100×8` GIF on a `72×16` display is center-cropped horizontally and centered vertically.

**Supported GIF features:** Global and per-frame Local Color Tables, interlacing, sub-frame rectangles, 1-bit transparency (composited over the `fill` color, black by default), all 4 disposal methods, per-frame delays (delays `< 20 ms` are clamped to `100 ms` matching standard browser behavior), and `NETSCAPE2.0` loop counts.

**Optional query parameters:**
- `?fill=<color>` — background color displayed beneath transparent GIF pixels and centered margins (accepts any [color string](#color-formats) such as `white`, `0x202028`, `e0e0e0`, `amber`; defaults to black `#000000`).
- `?loop=<n>` — override loop count (`0` = loop forever, `1` = play once and hold last frame, `N` = play `N` times). If omitted, honors the GIF's `NETSCAPE2.0` loop count (multi-frame GIFs without `NETSCAPE2.0` loop infinitely).
- `?fit=<crop|contain|stretch>` — sizing mode (`crop` default center-crops/centers; `contain` scales preserving aspect ratio to fit inside the display; `stretch` fills exact display dimensions).
- `?speed=<0.1..10.0>` — playback speed multiplier (default `1.0`).

**Playback control endpoints:**
- `POST /animate/pause` — freeze playback on the current frame.
- `POST /animate/resume` — resume paused playback.
- `POST /animate/speed?value=<0.1..10.0>` (or JSON `{"speed":2.0}`) — adjust playback speed live.

```bash
# Play an animated GIF (use --data-binary so curl does not alter binary bytes)
curl -X POST --data-binary @nyan.gif http://127.0.0.1:7433/animate

# Composite a dark-foreground transparent GIF over a light background
curl -X POST --data-binary @examples/cat_chase-72x16.gif "http://127.0.0.1:7433/animate?fill=white"

# Play once over a custom hex background and hold on the last frame
curl -X POST --data-binary @intro.gif "http://127.0.0.1:7433/animate?fill=0x303040&loop=1"
```

```json
{
  "ok": true,
  "format": "gif",
  "width": 72,
  "height": 16,
  "source_width": 100,
  "source_height": 20,
  "frames": 12,
  "duration_ms": 1200,
  "loop": 0,
  "speed": 1.00,
  "fill": "#000000",
  "active": true
}
```

Any subsequent framebuffer write (`/frame`, `/draw`, `/fill`, `/pixel`, `/clear`, another `/animate`) or `POST /demo?enabled=1` automatically stops the active GIF animation.

**`400` errors:** empty body, invalid `?fill=` or `?loop=` value, corrupt/truncated GIF, or exceeding the decoder's safety caps (4096×4096 source dimensions, 4096 frames, or 32 MiB decoded frame buffer).

### GET /animate

**Methods:** `GET` · **Alias:** `/api/animate`

Returns whether a GIF animation is currently loaded, along with its paused state, playback speed, dimensions, frame count, fill color, and current frame index.

```json
{"active":true,"paused":false,"speed":1.00,"width":72,"height":16,"source_width":100,"source_height":20,"frames":12,"current_frame":3,"duration_ms":1200,"loop":0,"fill":"#000000"}
{"active":false}
```

### DELETE /animate

**Methods:** `DELETE` · **Alias:** `/api/animate`

Stops the active GIF animation while keeping the currently displayed frame on screen. Returns `{"ok":true,"active":false}`.

---

## Pixels

### GET /pixel

**Methods:** `GET`

Reads one pixel's displayed RGB color (with the monochrome filter applied if enabled). Requires integer query parameters `x` and `y` within `0..W-1` and `0..H-1`.

```bash
curl "http://127.0.0.1:7433/pixel?x=10&y=5"
```

```json
{"x":10,"y":5,"r":0,"g":255,"b":204,"hex":"#00ffcc"}
```

**`400` errors:** missing/non-integer `x` or `y`, or coordinates outside the matrix bounds.

### POST /pixel

**Methods:** `POST`, `PUT`

Sets a single pixel.

- **Coordinates:** read from query `x` and `y`; if either is absent, falls back to JSON body `"x"` and `"y"`.
- **Color:** resolved using the exact same priority order as [`POST /fill`](#post-fill). Coordinates and color may be mixed across query and JSON body.

```bash
curl -X POST "http://127.0.0.1:7433/pixel?x=10&y=5&color=0x00ffcc"
curl -X POST "http://127.0.0.1:7433/pixel?x=10&y=5&r=0&g=255&b=204"
curl -X POST http://127.0.0.1:7433/pixel -d '{"x":10,"y":5,"color":"#00ffcc"}'
```

```json
{"ok":true,"x":10,"y":5,"r":0,"g":255,"b":204}
```

Out-of-range coordinates return `400`. Because each call counts as a full framebuffer write, prefer a batched [`POST /draw`](#post-draw) (using `"op": "pixel"`) or [`POST /frame`](#post-frame) when updating multiple pixels.

---

## Display settings

### GET /brightness

**Methods:** `GET`

Returns the current simulated LED brightness (`0–100`).

```bash
curl http://127.0.0.1:7433/brightness
```

```json
{"brightness":100}
```

### POST /brightness

**Methods:** `POST`, `PUT`

Sets simulated LED brightness to an integer `0–100`. Affects only GUI rendering; stored pixels and readback do not change.

| Priority | Source | Example |
|---|---|---|
| 1 | Query `value` | `?value=75` |
| 2 | JSON `"brightness"` | `{"brightness":75}` |
| 3 | JSON `"value"` | `{"value":75}` |
| 4 | Bare integer body (optional whitespace) | `75` |

Non-integers, trailing characters (`75abc`), decimals (`7.5`), and values outside `0..100` return `400`.

```bash
curl -X POST "http://127.0.0.1:7433/brightness?value=60"
curl -X PUT  http://127.0.0.1:7433/brightness -d 60
```

```json
{"ok":true,"brightness":60}
```

### Idle dimming

**Methods:** `GET`, `POST`, `PUT`, `DELETE` · **Path:** `/idle`

Automatically dims GUI brightness to a target level (`0–100`, default `20`) after `timeout_sec` seconds without API writes or user interaction, smoothly fading over 1 second and waking immediately on the next write or click. The same setting can be applied at startup with `--idle-dim` and `--idle-brightness`.

- **`POST`/`PUT`** takes `timeout_sec` (alias `timeout`, `0..86400` seconds; `0` disables) and/or `brightness` (`0..100`), either as query parameters (`?timeout=300&brightness=15`) or as a JSON object. Fields you leave out keep their current values. Returns `{"ok":true,"enabled":true,"timeout_sec":300.00,"brightness":15}`, or `400` if neither field is valid.
- **`GET`** returns the current settings and whether the display is dimmed right now.
- **`DELETE`** disables idle dimming and returns `{"ok":true,"enabled":false,"timeout_sec":0}`.

```bash
curl -X POST http://127.0.0.1:7433/idle -d '{"timeout_sec":300,"brightness":15}'
curl http://127.0.0.1:7433/idle
curl -X DELETE http://127.0.0.1:7433/idle
```

```json
{"enabled":true,"timeout_sec":300.00,"brightness":15,"dimmed":false}
```

### GET /monochrome

**Methods:** `GET` · **Alias:** `/mono`

Returns whether the BT.709 monochrome tint filter is active and its tint color.

```json
{"enabled":true,"r":255,"g":191,"b":0,"hex":"#ffbf00"}
{"enabled":false,"color":null}
```

### POST /monochrome

**Methods:** `POST`, `PUT` · **Alias:** `/mono`

Applies a single-color phosphor/LED tint while preserving each pixel's perceptual luminance (ITU-R BT.709 in linear light). Stored colors remain intact underneath and reappear when the filter is turned off.

Accepts any [color string](#color-formats) (not `[r,g,b]` arrays or separate `r`/`g`/`b` channels), checked in this order:

| Priority | Source | Enable | Disable |
|---|---|---|---|
| 1 | Query `color` | `?color=0xffbf00`, `?color=amber` | `?color=off`, `none`, `false`, `null` |
| 2 | Query `enabled` | — | `?enabled=0`, `?enabled=false` |
| 3 | JSON object | `{"color":"#00ff00"}` | `{"color":null}`, `{"color":"off"}`, `{"enabled":false}` |
| 4 | JSON string | `"#00ff00"` | `"off"`, `"none"` |
| 5 | JSON `null` | — | `null` |
| 6 | Plain-text body | `#ffbf00`, `0xffbf00`, `amber`, `#0f0` | `off`, `none`, `false`, `null` |

```bash
curl -X POST http://127.0.0.1:7433/monochrome -d '{"color":"#00ff00"}'
curl -X POST http://127.0.0.1:7433/monochrome -d amber
curl -X POST "http://127.0.0.1:7433/monochrome?color=off"
```

```json
{"ok":true,"enabled":true,"r":0,"g":255,"b":0,"hex":"#00ff00"}
{"ok":true,"enabled":false,"color":null}
```

Returns `400` if no valid color or disable token is provided (including `{"enabled":true}` without a color).

### DELETE /monochrome

**Methods:** `DELETE` · **Alias:** `/mono`

Turns the monochrome filter off. Returns `{"ok":true,"enabled":false,"color":null}`.

### POST /demo

**Methods:** `POST`

Starts or stops the built-in 60 Hz demo animation (off by default unless launched with `--demo`).

| Request | Behavior |
|---|---|
| `POST /demo` or `?enabled=1` | Starts the demo animation and stops any scrolling text |
| `POST /demo?enabled=0` or `?enabled=false` | Stops the demo; the last rendered demo frame stays on screen |

```bash
curl -X POST "http://127.0.0.1:7433/demo?enabled=0"
```

```json
{"ok":true,"demo_active":false}
```

### GET /run

**Methods:** `GET`

Lists the built-in programs, any user `.lua` scripts in `~/.config/markee/scripts/`, and the one that is running (`null` if none).

```json
{"running":"clock","apps":["demo","clock","weather","life","shapes","plasma","jump","pomodoro","sky","sysmon","carousel","now_playing","uptime","next_meeting","git_watch","pr_watch","log_watch"],"scripts":[]}
```

### POST /run

**Methods:** `POST`

Runs a built-in program or user Lua script in place of whatever is shown. All built-in applets (except `demo`) run on Markee's embedded **Lua 5.4** runtime — zero Python or external dependencies required. One program runs at a time. Like the demo, any framebuffer write stops it, and a `/notify` pauses it and then resumes it.

| Program | What it shows |
|---|---|
| `demo` | The built-in demo animation (same as `POST /demo`) |
| `clock` | Big seven-segment LED clock (`examples/lua/clock.lua`). Click or press action button to cycle colors |
| `weather` | Current conditions, temperature, 12-hour sparkline and rain bars from [Open-Meteo](https://open-meteo.com) (`examples/lua/weather.lua`; uses system `curl`) |
| `life` | Conway's Game of Life with aging color trails and auto-resow (`examples/lua/life.lua`). Click to re-seed |
| `shapes` | Vivid randomly placed rectangles, rounded rects, and ovals (`examples/lua/shapes.lua`). Click to clear |
| `plasma` | Smooth 30 Hz 24-bit RGB plasma animation (`examples/lua/plasma.lua`) |
| `jump` | One-button runner game at 30 FPS (`examples/lua/jump.lua`). Press Space/Enter or click to jump |
| `pomodoro` | Focus / Pomodoro timer (`examples/lua/pomodoro.lua`) with icons, cycle dots, chimes, and click-to-skip |
| `sky` | Tonight's moon phase, sunrise/sunset, day length, and daylight bar (`examples/lua/sky.lua`) |
| `sysmon` | Live CPU sparkline, memory bar, and network throughput (`examples/lua/sysmon.lua`) |
| `carousel` | Rotating status cards (clock, date, sys, git, weather) with Space/click advance (`examples/lua/carousel.lua`) |
| `now_playing` | Spotify/Apple Music (macOS) or `playerctl` (Linux) track display with clickable play/pause & next controls (`examples/lua/now_playing.lua`) |
| `uptime` | HTTP/HTTPS and TCP `host:port` uptime checks with strip & change notifications (`examples/lua/uptime.lua`) |
| `next_meeting` | Next meeting from an `.ics` file or URL with countdown, 2-min bell, and start chime (`examples/lua/next_meeting.lua`) |
| `git_watch` | Local git branch/dirty monitor or GitHub Actions CI watcher (`examples/lua/git_watch.lua`) |
| `pr_watch` | GitHub PR review & CI check strip via `gh` CLI (`examples/lua/pr_watch.lua`) |
| `log_watch` | Log file tailer (survives rotation/truncation) flashing matching lines (`examples/lua/log_watch.lua`) |
| `<script>` | Any `<script>.lua` file in `$XDG_CONFIG_HOME/markee/scripts/` (or `~/.config/markee/scripts/`) |

| Parameter | Values | Default |
|---|---|---|
| `app` | Built-in program name or user script stem (required) | — |
| `city` | City name for `weather` (and `sky`/`carousel` fallback), at most 95 printable characters | `weather_city` in `config.ini` |
| `units` | `c` or `f` (also `celsius`, `fahrenheit`) | `weather_units` in `config.ini`, else `c` |
| `24h` | `1`/`true` for a 24-hour clock, `0`/`false` for 12-hour | `clock_24h` in `config.ini`, else 12-hour |
| `lat`, `lon` | Coordinates for `sky` (`lat` in `-90..90`, `lon` in `-180..180`; pass both) | `sky_lat`/`sky_lon` in `config.ini` |
| `targets` | Comma-separated `URL` or `host:port` (optional `NAME=...`) for `uptime` | `uptime_targets` in `config.ini` |
| `ics` | Path or `https://`/`webcal://` URL for `next_meeting` | `meeting_ics` in `config.ini` |
| `repo` | Local git repo path (`git_watch`/`carousel`) or `owner/repo` (`pr_watch`) | `git_repo`/`pr_repo` in `config.ini` |
| `github` | GitHub `owner/repo` for Actions in `git_watch` | `git_github` in `config.ini` |
| `pr` | PR number or branch for `pr_watch` | `pr_number` in `config.ini` |
| `path`, `match` | Log file path and optional Lua match pattern for `log_watch` | `log_path`/`log_match` in `config.ini` |

With no city, `weather` shows `SET CITY`. While it fetches it shows `LOADING`. It can also show `CITY NOT FOUND`, `OFFLINE` or `NEEDS CURL`. An unknown `app` or a bad parameter returns `400`.

```bash
curl -X POST "http://127.0.0.1:7433/run?app=weather&city=Portland&units=f"
curl -X POST "http://127.0.0.1:7433/run?app=sky&lat=45.52&lon=-122.68"
curl -X POST "http://127.0.0.1:7433/run?app=sysmon"
```

```json
{"ok":true,"running":"weather"}
```

#### Embedded Lua scripting API (`markee.*`)

Custom `.lua` scripts placed in `~/.config/markee/scripts/` (or opened via **Run → Run Lua Script…** / drag-and-drop on macOS) run in a sandboxed Lua 5.4 VM (16 MiB memory cap, no `io`/`os.execute`/`package`) with the global `markee` module:

* `markee.size()` → `w, h`
* `markee.draw(ops)` — table of `/draw` op objects (or JSON string)
* `markee.frame(rgb_bytes)` — raw `w * h * 3` RGB24 byte string
* `markee.clear([color])` — clear frame to black or a color string
* `markee.notify(opts)` — transient notification banner (`{text, color, bg, border, ttl, sound, scroll, speed}`)
* `markee.running()` / `markee.sleep(sec)` — interruptible lifecycle loop
* `markee.events([timeout_sec])` — returns `{ {id, type, x, y, detail}, ... }`
* `markee.sound(name [, vol])` / `markee.melody(notes [, vol])` — play audio alerts
* `markee.now()` / `markee.wall_time()` — monotonic seconds / realtime `(sec, nsec)`
* `markee.platform()` — `"macos"` or `"linux"`
* `markee.sys_stats()` — `{ cpu, mem, net_kbps }`
* `markee.config()` — active `[programs]` options from `config.ini` and `/run` query params
* `markee.http_get(https_url [, params])` / `markee.http_probe(url [, timeout])` / `markee.tcp_probe(host, port [, timeout])`
* `markee.read_file(path [, offset, max_bytes])` → `data, size, inode` (read-only)
* `markee.exec(argv)` — run allowlisted local tools (`git`, `gh`, `osascript`, `playerctl`) without a shell
* `markee.json_decode(str)` — JSON decoder
* `markee.hsv(h, s, v)` / `markee.hsv_hex(h, s, v)` — HSV (0..1) color helpers

Add `-- title: My Widget` in the first few lines of a user script to customize its label in the **Run** menu.

---

## Alert sounds

`markee` synthesizes 3 gentle, non-alarming notification sounds in software—no external audio files required. Up to 4 overlapping instances of each sound can ring out simultaneously.

| ID | Name | Character | Duration |
|---|---|---|---|
| `1` | `ding` | Warm single desk-bell ding (`G5`) | 650 ms |
| `2` | `chime` | Gentle two-note ascending fifth chime (`C5 → G5`) | 850 ms |
| `3` | `bell` | Soft three-note sparkling major triad (`D5 → F#5 → A5`) | 1050 ms |

### GET /alert

**Methods:** `GET` · **Aliases:** `/alerts`, `/api/alert`, `/api/alerts`

Returns audio playback readiness, total alerts triggered since startup, and the catalog of available sounds.

```bash
curl http://127.0.0.1:7433/alert
```

```json
{
  "audio_ready": true,
  "alerts_played": 2,
  "sounds": [
    {"id":1,"name":"ding","description":"Warm single desk-bell ding","duration_ms":650},
    {"id":2,"name":"chime","description":"Gentle two-note ascending chime","duration_ms":850},
    {"id":3,"name":"bell","description":"Soft three-note sparkling bell triad","duration_ms":1050}
  ]
}
```

### POST /alert

**Methods:** `POST` · **Paths:** `/alert`, `/alert/<id|name>` · **Aliases:** `/api/alert`, `/api/alert/<id|name>`

Plays one of the 3 built-in alert sounds. Specify the sound in the path (`/alert/1`, `/alert/2`, `/alert/3`, `/alert/ding`, `/alert/chime`, `/alert/bell`) or via `POST /alert`.

On `POST /alert`, the sound is selected from the first source present (defaulting to `1` / `ding` if omitted):

| Priority | Source | Example |
|---|---|---|
| 1 | Query `sound` or `id` | `?sound=2`, `?sound=chime`, `?id=3` |
| 2 | JSON object `"sound"` or `"id"` | `{"sound":2}`, `{"sound":"bell"}` |
| 3 | JSON number or string | `2`, `"chime"` |
| 4 | Plain-text body | `2`, `chime` |

Optional **`volume`** (`0–100`, default `100`) may be supplied via `?volume=75` or JSON `{"volume":75}` on either `/alert` or `/alert/<id|name>`.

```bash
# Direct path (ID or name)
curl -X POST http://127.0.0.1:7433/alert/1
curl -X POST http://127.0.0.1:7433/alert/chime
curl -X POST "http://127.0.0.1:7433/alert/bell?volume=70"

# Default sound (ding) or parameter-based selection
curl -X POST http://127.0.0.1:7433/alert
curl -X POST "http://127.0.0.1:7433/alert?sound=2&volume=80"
curl -X POST http://127.0.0.1:7433/alert -d '{"sound":"bell","volume":60}'

# Custom bell/chime melody (notes A-G with optional #/b, octave 2-7, :duration_ms; R for rest)
curl -X POST http://127.0.0.1:7433/alert -d '{"melody":"C5:120,E5:120,G5:240","volume":75}'
```

**Custom melodies:** pass `melody` as a JSON string or as `?melody=` to play a short bell-tone sequence in place of a built-in sound. Notes are separated by commas or spaces. Each note is a letter `A`–`G`, an optional `#` or `b`, and an octave `2`–`7` (for example `C5`, `F#4`, `Bb3`), or `R` (or `-`) for a rest, followed by an optional `:<ms>` duration (`30..2000`, default `160`). A melody can have up to 32 notes and last up to 5 seconds in total. A melody response looks like `{"ok":true,"melody":"C5:120,E5:120,G5:240","volume":75,"played":true}`. Invalid syntax returns `400`.

A built-in sound returns:

```json
{"ok":true,"id":2,"name":"chime","volume":80,"played":true}
```

`"played"` is `false` when markee was launched with `--mute` (`--no-audio`) or when no audio output device is available.

| Status | Cause |
|---|---|
| `404 Not Found` | Unknown sound in path (`/alert/99`, `/alert/siren`) |
| `400 Bad Request` | Invalid `sound`/`id` parameter or body, or `volume` outside `0..100` |
| `405 Method Not Allowed` | Wrong HTTP method (e.g., `GET /alert/1` or `DELETE /alert`) |

---

## Events

### GET /events

**Methods:** `GET`, `POST` · **Alias:** `/api/events`

Exposes a 64-entry ring buffer of interactive GUI clicks (`click` with LED pixel `x`, `y` and `left`/`right`), bezel taps or `Space`/`Enter` presses (`button`), and API framebuffer updates (`frame`).

- **JSON polling (default):** `GET /events?since=<id>&wait=<ms>` (`wait` `0..5000` ms enables long-polling).
- **Server-Sent Events (SSE):** send `Accept: text/event-stream`, `?stream=1`, or `?format=sse` (optional `&max=<n>` closes the stream after `n` events). An SSE response always closes the connection when it ends.

```bash
# Poll recent events
curl "http://127.0.0.1:7433/events?since=0"

# Stream live events via SSE
curl -N "http://127.0.0.1:7433/events?stream=1"
```

```json
{
  "last_id": 2,
  "events": [
    {"id":1,"type":"click","x":12,"y":7,"detail":"left"},
    {"id":2,"type":"button","detail":"bezel"}
  ]
}
```

`POST /events` accepts `{"type":"button"|"click","x":12,"y":7,"detail":"action"}` to inject a synthetic event for scripts or headless testing.

---

## GIF Recording

**Methods:** `POST`, `GET`, `DELETE` · **Path:** `/record` (alias `/api/record`)

Records live frames (including demo, animations, widgets, transitions, and monochrome tint) into an animated GIF89a:

```bash
curl -X POST "http://127.0.0.1:7433/record?fps=15&max_frames=300"
# ... let display animate ...
curl -X DELETE -o capture.gif http://127.0.0.1:7433/record
```

- **`POST /record`** starts (or restarts) a recording. Optional `?fps=<2..30>` (default `15`) and `?max_frames=<1..1200>` (default `300`); recording stops on its own after `max_frames` frames (fewer on very large matrices, where memory sets a lower cap), and the captured frames are kept until `DELETE`. Returns `{"ok":true,"recording":true,"fps":15,"max_frames":300}`.
- **`GET /record`** returns `{"recording":true,"frames":42,"fps":15,"max_frames":300}`.
- **`DELETE /record`** stops recording and returns the animated GIF as `image/gif`, or `400` if nothing was recorded.

In GUI mode, press `R` to start/stop recording to `recording.gif` in the working directory.

---

## Local control

### Local control socket

Besides TCP, every running markee serves this same API on a per-user Unix domain socket named after its port:

- `$XDG_RUNTIME_DIR/markee-<port>.sock` (for example `/run/user/1000/markee-7433.sock`), or
- `${TMPDIR:-/tmp}/markee-<uid>-<port>.sock` when `XDG_RUNTIME_DIR` is unset (macOS).

The socket is created mode `0600`, so only the user who started markee can connect, and requests on it **skip the `--token` check** (and the browser Origin check). The startup banner prints its path. Markee removes it on exit and replaces a stale one left by a crash.

- The [client subcommands](../README.md#client-cli-subcommands) use it automatically for loopback targets (`127.0.0.1`, `::1`, `localhost`), so `markee say hi` works without the token. Remote targets and `--discover` use TCP.
- It makes markee **single-instance per port**: launching `markee` again while one is running raises the running window and exits instead of failing to bind the port. Use a different `--port` to run several displays.
- Under systemd, markee accepts the socket from socket activation (`LISTEN_FDS`); see [`packaging/README.md`](../packaging/README.md).
- With `curl`: `curl --unix-socket "$XDG_RUNTIME_DIR/markee-7433.sock" http://localhost/info`.

### POST /window/raise

Brings the markee window to the front (restoring it if minimized). A second `markee` launch calls this on the running instance. Returns `{"ok":true}`. In `--headless` mode it does nothing and still returns `200`. Whether the window actually takes focus is up to the window manager (on Hyprland, enable `misc:focus_on_activate`).

---

## Testing

### POST /debug/tick

**Methods:** `POST` · **Alias:** `/api/debug/tick`

Start markee with `--fake-time` to freeze its clock at `0`. The clock then moves only when you call `POST /debug/tick?ms=N`, so tests get the same frames on every run. These follow the fake clock:

- scrolling text, GIF animation, widgets (`clock`, `countdown`), transitions, the demo;
- notification `ttl`, `/draw?ttl=`, idle dimming and GIF recording;
- Lua applets: `markee.now`, `markee.sleep`, `markee.events` timeouts and `markee.wall_time` (start wall time plus fake time).

These stay on real time: Lua `os.time`/`os.date`/`os.clock`, `markee.http`/`markee.exec` timeouts, alert audio, and the GUI's LED style effects (incandescent fade, flip-dot flips).

| Parameter | Values |
|---|---|
| `ms` | Milliseconds to advance, integer `0`–`3600000` (required) |

The response comes after the display loop has ticked at the new time, so a following `GET /frame` shows built-in animations at that time. A Lua applet wakes on the tick and draws on its own thread, so its next frame can arrive a few milliseconds later.

```bash
markee --headless --fake-time -p 7433 &
curl -X POST "http://127.0.0.1:7433/demo?enabled=1"
curl -X POST "http://127.0.0.1:7433/debug/tick?ms=500"
curl -o t500.png  http://127.0.0.1:7433/frame
```

```json
{"ok":true,"ms":500,"now_ms":500,"ticked":true}
```

`now_ms` is the fake time after the tick. `ticked` is `false` if the display loop did not reach the new time within 1 second.

| Status | Cause |
|---|---|
| `400` | `ms` missing, not an integer, or outside `0`–`3600000` |
| `405` | Method other than `POST` |
| `409` | markee was not started with `--fake-time` |

---

## Recipes

### Show a build notification with a chime (shell)

```bash
curl -s -X POST http://127.0.0.1:7433/draw -d '[
  { "op": "clear", "color": "#001408" },
  { "op": "rect", "x": 0, "y": 0, "w": 72, "h": 16, "color": "green" },
  { "op": "text", "x": 8, "y": 4, "text": "BUILD OK!", "color": "warmwhite" }
]' >/dev/null
curl -s -X POST http://127.0.0.1:7433/alert/chime >/dev/null
```

### Live digital clock in a shell loop

```bash
while true; do
  curl -s -X POST http://127.0.0.1:7433/draw \
    -d "[{\"op\":\"clear\"},{\"op\":\"text\",\"x\":12,\"y\":4,\"text\":\"$(date +%H:%M:%S)\",\"color\":\"amber\"}]" >/dev/null
  sleep 1
done
```

### Stream raw frames at 60 FPS (Python, stdlib only)

Reuse a **single HTTP/1.1 Keep-Alive connection** for smooth 60 FPS streaming:

```python
import http.client, time

W, H = 72, 16
conn = http.client.HTTPConnection("127.0.0.1", 7433)
t0 = time.monotonic()
for n in range(600):                                    # ~10 seconds
    frame = bytearray(W * H * 3)
    x = n % W
    for y in range(H):
        i = (y * W + x) * 3
        frame[i:i + 3] = b"\xff\x80\x00"                # orange column sweeping across
    conn.request("PUT", "/frame.rgb", body=bytes(frame))
    conn.getresponse().read()                           # drain response before next request
    time.sleep(max(0, t0 + (n + 1) / 60 - time.monotonic()))
```

See [`examples/lua/plasma.lua`](../examples/lua/plasma.lua) for the built-in plasma animation, and [`examples/clients/`](../examples/clients/README.md) for zero-dependency HTTP client examples in Node.js, Python, Go, and Ruby.

### Upload a PNG rendered with Pillow

```python
from PIL import Image, ImageDraw
import io, urllib.request

img = Image.new("RGB", (72, 16), "black")
ImageDraw.Draw(img).text((2, 2), "hello", fill=(255, 191, 0))
buf = io.BytesIO()
img.save(buf, "PNG")
urllib.request.urlopen(urllib.request.Request(
    "http://127.0.0.1:7433/frame", data=buf.getvalue(), method="POST",
    headers={"Content-Type": "image/png"}))
```

### Resize any image with ImageMagick

```bash
magick photo.jpg -resize 72x16^ -gravity center -extent 72x16 png24:- \
  | curl -X POST --data-binary @- http://127.0.0.1:7433/frame
```

### Browser or Node.js (`fetch`)

CORS headers allow all origins. Without `--token`, markee refuses (`403`) browser requests whose `Origin` is not a loopback page (`localhost`, `127.0.0.1`, `[::1]`, any port) or markee's own address, so a random website cannot drive your display. With `--token`, any origin that sends the token is allowed. Local pages can call markee directly:

```js
await fetch("http://127.0.0.1:7433/draw", {
  method: "POST",
  body: JSON.stringify([
    { op: "clear" },
    { op: "text", x: 2, y: 4, text: new Date().toLocaleTimeString(), color: "cyan" },
  ]),
});

const png = await (await fetch("http://127.0.0.1:7433/frame")).blob();
```

### Raw TCP socket (no HTTP library)

```bash
printf 'POST /fill?color=0x00ff00 HTTP/1.1\r\nHost: x\r\nContent-Length: 0\r\nConnection: close\r\n\r\n' \
  | nc 127.0.0.1 7433
```

---

## Protocol details and limits

### Responses, errors, and CORS

- Successful write endpoints return `200 OK` with JSON containing `"ok": true`.
- Errors return valid, JSON-escaped `{"error": "<message>"}`.
- All JSON request bodies (`/draw`, `/notify`, `/fill`, `/pixel`, `/brightness`, `/idle`, `/monochrome`, `/alert`, `/events`, `/animate/speed`) are parsed with a strict recursive-descent JSON parser. Query parameters are URL-decoded (`%XX` and `+` → space).
- Every response includes `Content-Length` and open CORS headers:

```http
Access-Control-Allow-Origin: *
Access-Control-Allow-Methods: GET, POST, PUT, DELETE, OPTIONS
Access-Control-Allow-Headers: Content-Type, Accept, Authorization
```

| Status | Meaning |
|---|---|
| `200 OK` | Request succeeded |
| `204 No Content` | `OPTIONS` CORS preflight |
| `403 Forbidden` | Browser request from a foreign `Origin` while no `--token` is set |
| `413 Payload Too Large` | `Content-Length` over 1 MiB (closes the connection) |
| `401 Unauthorized` | `--token` is set and the request has no valid `Authorization: Bearer` header or `?token=` (response includes `WWW-Authenticate: Bearer`) |
| `400 Bad Request` | Missing/invalid parameter, wrong frame dimensions, invalid PNG/JSON, or malformed HTTP (malformed HTTP also closes the connection) |
| `404 Not Found` | Unknown path or unknown `/alert/<id\|name>` sound |
| `405 Method Not Allowed` | Known path called with an unsupported method; the `Allow` header lists valid methods |
| `414 URI Too Long` | Path > 255 bytes, query > 511 bytes, or request line > 1023 bytes (closes the connection) |
| `500 Internal Server Error` | PNG encoding failure or out of memory |
| `503 Service Unavailable` | All 32 concurrent client slots are in use (closes the connection) |

### Connections and resource limits

| Setting | Value |
|---|---|
| Concurrency model | One detached thread per TCP connection; requests on a connection are processed sequentially |
| Keep-Alive | Enabled by default for HTTP/1.1, disabled for HTTP/1.0 (overridden by `Connection` header) |
| Idle / read / write timeout | 5 seconds |
| Max concurrent connections | 32 (additional connections receive `503`) |
| Max request body | 1 MiB, `413` above that (`Content-Length` or `Transfer-Encoding: chunked`; honors `Expect: 100-continue`) |
| Max total request headers | 16 KiB |
| Max request line / path / query | 1,023 / 255 / 511 bytes |
| Bind addresses | IPv4, IPv6, or hostname via `--host` (defaults to `127.0.0.1`) |

### Security note

By default the HTTP API has no authentication; browser requests are accepted only from loopback pages and markee's own origin (other origins get `403`). When exposing `markee` on a LAN (`--host 0.0.0.0` or `::`), pass `--token <secret>` (or set `MARKEE_TOKEN=<secret>`). When enabled, all endpoints except `OPTIONS` CORS preflight require `Authorization: Bearer <secret>` or `?token=<secret>` and return `401 Unauthorized` otherwise. Tokens are compared in constant time. The client subcommands and the Python examples send the token for you when given `--token` or `MARKEE_TOKEN`; the [Web Playground](#web-playground) reuses the `?token=` it was opened with. Prefer the header to `?token=`, since query strings tend to end up in shell history and logs.

The [local control socket](#local-control-socket) is not covered by the token: access to it is limited by its `0600` file mode to the user running markee.
