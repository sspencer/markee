# `markee://` URL scheme (macOS)

`Markee.app` registers the `markee://` URL scheme with macOS. Opening a `markee://` link drives the display directly, in-process: no HTTP request, port, or `--token` needed. Use it from Terminal (`open`), Shortcuts, Raycast, Alfred, AppleScript, Automator, or a link in any app.

```sh
open 'markee://say?text=Build+passed&color=green'
open 'markee://notify?text=Done&sound=chime'
open 'markee://timer/5m'
open 'markee://clear'
```

## Requirements

- macOS, using the app bundle built by `packaging/build-macos-app.sh`. The scheme is declared in the bundle's `Info.plist`; the bare `markee` binary and Linux builds do not receive `markee://` links (use the [HTTP API](API.md) or the CLI subcommands there).
- Launch `Markee.app` once (or move it to `/Applications`) so Launch Services learns about the scheme.
- If Markee isn't running, opening a link launches it; the link is queued and runs once the window is up.

## URL format

```
markee://<action>[/<value>][?<param>=<value>&...]
```

- `<action>` is case-insensitive (`say`, `SAY`).
- Most actions take their main value either as a path segment or a query parameter: `markee://timer/5m` equals `markee://timer?duration=5m`. The query parameter wins when both are given.
- Percent-encode values. In query parameters `+` means a space; in the path segment use `%20` (`markee://say/Hello%20world`).
- **Never put a raw `#` in the URL** — everything after it is a fragment and is ignored. Write colors as `0xff5500`, `ff5500`, `%23ff5500`, or a name like `amber` (see [Color formats](API.md#color-formats)).
- Quote the URL in a shell (`open '...'`) so `&` and `?` aren't interpreted.

## Actions

| Action | Value (path or param) | Other parameters | Effect |
|--------|-----------------------|------------------|--------|
| `say` | `text` (required) | `color`, `bg`, `font`, `label`, `border`, `scroll`, `speed`, `sound`, `ttl` | Show text; stays until replaced unless `ttl` is set |
| `notify` | `text` (required) | same as `say` | Like `say`, but a temporary notification (`ttl` default 5 s) that restores the previous display |
| `clear` | — | — | Clear the display |
| `alert` | `sound` or `melody` (default `ding`) | `volume` (0–100, default 100) | Play an alert sound (`ding`, `chime`, `bell`, or `1`–`3`) or a custom melody |
| `clock` | — | `color`, `bg`, `font`, `format` | Show a live clock |
| `timer` | `duration` or `seconds` (required) | `color`, `bg`, `font`, `sound`, `bar` | Countdown timer |
| `demo` | `active` or `value`: `true`, `false`, `toggle` | — | Start/stop the demo animation; no value toggles |
| `brightness` | `value`: 0–100 (required) | — | Set display brightness |
| `shape` | `value`: pixel style name (required) | — | Change pixel style (same names as `--pixel-shape`) |
| `case` | `value`: `white`, `charcoal`, `orange`, `retro`, … (required) | — | Change enclosure theme (same names as `--case`) |
| `monochrome` (`mono`) | `value` or `color`: a color, `on`, `off`, `toggle` | — | Monochrome tint filter; no value toggles. `on` uses the last/configured tint (amber by default) |
| `draw` | — | `ops` (required), `ttl`, `clear_after` | Run a URL-encoded JSON [draw op list](API.md#draw-operations) |

### Parameter details

| Parameter | Values | Default |
|-----------|--------|---------|
| `color`, `bg`, `border` | Any [color format](API.md#color-formats) (no raw `#`) | `warmwhite` on `black`; no border |
| `font` | A [font](API.md#fonts) name, e.g. `6x8`, `3x5`, `8x8` | `6x8` |
| `label` | Small caption shown above the text (`say`/`notify`) | none |
| `scroll` | `true`/`false` (also `1`/`0`, `yes`/`no`, `on`/`off`) | `false` |
| `speed` | Scroll speed, `>0`–`1000` | renderer default |
| `ttl`, `clear_after` | Seconds, `>0`–`86400` | `say`: none, `notify`: `5` |
| `sound` | Alert name/number or melody; played with the text, or when a timer ends | none |
| `format` | `24h`, `24hm`, `12h`, `12hm` | `24h` |
| `duration` | `90`, `90s`, `5m`, `1h30m`, `1.5m` | — |
| `bar` | Show the timer progress bar: `true`/`false` | `true` |

## Examples

```sh
# Text
open 'markee://say/Hello'
open 'markee://say?text=Deploying...&color=amber&label=CI'
open 'markee://say?text=This+is+a+long+scrolling+message&scroll=true'
open 'markee://notify?text=Build+OK&color=green&border=green&ttl=8&sound=chime'

# Widgets
open 'markee://clock?format=12hm&color=0x00ffb4'
open 'markee://timer?duration=25m&sound=bell'

# Sound
open 'markee://alert/chime'
open 'markee://alert?sound=bell&volume=40'

# Display controls
open 'markee://brightness/60'
open 'markee://case/retro'
open 'markee://monochrome/amber'
open 'markee://mono/off'
open 'markee://demo/toggle'
open 'markee://clear'

# Raw draw ops: [{"op":"fill","color":"navy"}]
open 'markee://draw?ops=%5B%7B%22op%22%3A%22fill%22%2C%22color%22%3A%22navy%22%7D%5D'
```

From AppleScript: `open location "markee://alert/ding"`. In Shortcuts, use the **Open URLs** action.

## Errors

A bad URL (unknown action, missing `text`, out-of-range value, …) changes nothing. The reason is printed to stderr as `URL error (<url>): <reason>`, which you'll only see when Markee was started from a terminal.

## Security

Unlike the HTTP API, `markee://` links ignore `--token`: any local app, or a web page the user clicks through, can drive the display. Actions are limited to what's listed above — they can't read pixels, files, or settings.
