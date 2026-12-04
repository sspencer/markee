# `markee://` URL scheme (macOS and Linux)

Markee registers the `markee://` URL scheme with the desktop. Opening a `markee://` link drives the display directly: no port or `--token` needed. On macOS, use it from Terminal (`open`), Shortcuts, Raycast, Alfred, AppleScript, Automator, or a link in any app. On Linux, use `xdg-open`, a launcher, a browser link, or run `markee 'markee://...'` directly.

```sh
open 'markee://say?text=Build+passed&color=green'      # macOS
xdg-open 'markee://notify?text=Done&sound=chime'       # Linux
markee 'markee://timer/5m'                              # either: pass the link to the binary
```

## Requirements

**macOS:** use the app bundle built by `packaging/build-macos-app.sh`. The scheme is declared in the bundle's `Info.plist`. Launch `Markee.app` once (or move it to `/Applications`) so Launch Services learns about the scheme. The link runs in-process.

**Linux:** install with `make install`, the `.deb`, or the Arch package. They install `markee.desktop`, whose `MimeType=x-scheme-handler/markee` and `Exec=markee %u` make `xdg-open` hand links to `markee`. That process passes the link to the markee already running on the configured port, through its [local control socket](API.md#local-control-socket), and exits. If another app has claimed the scheme, run `xdg-mime default markee.desktop x-scheme-handler/markee`. The desktop entry also offers **Toggle Demo**, **Show Clock** and **Clear Display** actions, which use these links.

**Both:** if Markee isn't running, opening a link launches it; the link is queued and runs once the window is up. A running markee also accepts links over HTTP with [`POST /url`](#post-url).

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

From AppleScript: `open location "markee://alert/ding"`. In Shortcuts, use the **Open URLs** action. On Linux, any of the `open '...'` lines above work as `xdg-open '...'` or `markee '...'`.

## POST /url

A running markee runs a `markee://` link sent as the body of `POST /url` (`text/plain`), or as `?url=` for short links, and answers `{"ok":true}`, `400` with the reason for a bad link, or `503` if the window is busy. Over TCP this endpoint needs the `--token` like any other; over the local control socket it does not:

```sh
curl --unix-socket "$XDG_RUNTIME_DIR/markee-7433.sock" --data 'markee://say/Hi' http://localhost/url
```

## Errors

A bad URL (unknown action, missing `text`, out-of-range value, …) changes nothing. The reason is printed to stderr as `URL error (<url>): <reason>`, which you'll only see when Markee was started from a terminal. On Linux, a link handed to a running instance also prints the reason from the `markee 'markee://...'` process that passed it on, and that process exits with status 1.

## Security

Unlike the HTTP API, `markee://` links ignore `--token`: any local app, or a web page the user clicks through, can drive the display (on Linux the link travels over the user-only local control socket). Actions are limited to what's listed above — they can't read pixels, files, or settings.
