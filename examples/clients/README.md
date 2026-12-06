# Scripting Markee from External Languages

Markee exposes a plain HTTP + JSON API (default `http://127.0.0.1:7433`), so you can drive the display from any language with zero third-party packages.

Each script below performs the same short walkthrough:

1. Reads display size from `GET /info`
2. Draws a scene (icon, label, sparkline, progress bar) with `POST /draw`
3. Sends a transient notification with a chime via `POST /notify`
4. Counts clicks/button presses via long-polling `GET /events`

## Running

Start Markee first, then run any client (all honor `MARKEE_URL` and optional `MARKEE_TOKEN`):

```bash
# Node.js 18+ (built-in fetch)
node examples/clients/node_demo.mjs

# Python 3 (stdlib only)
python3 examples/clients/python_demo.py

# Go (stdlib only)
go run examples/clients/go_demo.go

# Ruby (stdlib only)
ruby examples/clients/ruby_demo.rb
```

To run applets **inside** Markee with no external runtime at all, see the built-in Lua applets in [../lua/](../lua/) or drop your own `.lua` scripts into `~/.config/markee/scripts/`.
