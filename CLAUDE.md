# markee

markee is a simulated 72x16 24-bit RGB LED matrix display. An HTTP API
(default `http://127.0.0.1:7433`) controls it. The same binary is also a CLI
client (`markee say`, `markee notify`, `markee info`, ...).

## Layout

- `src/`, `include/` — C11 sources and headers. One `.c` file per module.
  - `server.c` — HTTP server and all routes (`KNOWN_ROUTES[]` table near the top).
  - `draw.c` — `/draw` operations, fonts, built-in icons (`BUILTIN_ICONS[]`).
  - `renderer.c` — pixel styles (`PIXEL_SHAPE_NAMES[]`), cases, brightness.
  - `cli.c` — CLI subcommands. `main.c` — option parsing and startup.
  - `hooks.c` — C transport/CLI shim for built-in `claude-hook` and `antigravity-hook` (logic in embedded `examples/lua/hooks.lua`).
  - `backend_macos.m`, `macos_ui.m` — native macOS backend (AppKit + Metal). Objective-C, ARC.
  - `backend_raylib.c` — Linux/other backend (raylib). `backend_headless.c` — used by tests and fuzzers.
- `tests/test_api.c` — C unit and socket API tests (`static void test_*` functions).
- `tests/test_*.py` — Python repo checks. `test_repo_checks.py` checks that docs,
  completions, skills and C tables agree.
- `tests/fuzz/` — parser fuzzers (gif, json, draw, http).
- `third_party/` — vendored Lua 5.4, miniaudio and stb. **Do not edit.**
- `docs/API.md`, `docs/markee.1`, `README.md` — user docs.
- `completions/` — bash, zsh and fish completions.
- `examples/` — embedded Lua applets & built-in hooks (`examples/lua/`), multi-language HTTP clients (`examples/clients/`), and standalone bridges (`mcp_server.py`, `run.py`, `notify_bridge.py`).
- `packaging/` — macOS app, Homebrew, Arch, deb, systemd user unit.

## Commands

```bash
make                 # build ./markee
make test            # build and run test_api (+ Metal self-test on macOS) + Python tests
make sanitize        # tests with ASan + UBSan
make fuzz-smoke      # standalone ASan/UBSan fuzzers
make debug           # -O0 -g rebuild
make WARN_FLAGS="-Wall -Wextra -Wpedantic -Werror" all test_api   # same strict build as CI
python3 -m unittest discover -s tests -p "test_*.py" -v
```

Before you say that a change is complete, run `make test`. For changes to
parsers (`server.c`, `json.c`, `gif.c`, `url.c`, `draw.c`), also run
`make sanitize` and `make fuzz-smoke`.

## Rules

- C11, `-Wall -Wextra -Wpedantic`. CI adds `-Werror` on gcc and clang. Fix all warnings.
- The macOS binary must link only system frameworks. Do not add external libraries.
- Do not edit `third_party/` or anything in `build/`.
- Keep the code style of the file you edit (4-space indent, `snake_case`).
- Input from the network is not trusted. Check all lengths and sizes. Use bounded copies.
- When behavior changes, update the docs in the same change:
  `README.md`, `docs/API.md` and `docs/markee.1`.
- When you add or change an endpoint, CLI option, icon, sound, pixel shape or case,
  use the `/add-endpoint` skill. It lists all the files to change.
- The default branch is `master`.

## Test display

The user runs a markee display on a Linux computer named `ant` on the home LAN.
Use the `/ant-deploy` skill to build and restart markee there.
