---
name: add-endpoint
description: Add or change a markee HTTP API endpoint, CLI subcommand or option, draw op, icon, sound, pixel shape or case, and update every file that must agree (server, CLI, tests, docs, man page, completions, MCP server).
disable-model-invocation: true
argument-hint: "<what to add or change, e.g. 'GET/POST /volume to read and set alert volume'>"
---

# Add or change a markee API feature

Request: $ARGUMENTS

markee keeps the same facts in many files. `tests/test_repo_checks.py` and the
PR template check some of them. Use this checklist so no file is forgotten.

## 1. Plan

1. Read `docs/API.md` ("Endpoint reference at a glance") and the related code in
   `src/server.c` to find the nearest existing feature. Copy its pattern.
2. Tell the user the plan: method(s), path, aliases (`/api/...`), JSON body,
   responses and status codes, and the CLI subcommand (if any). Wait for approval
   if the request is unclear.

## 2. Change the files

Do only the items that apply.

| Area | File | What to change |
|---|---|---|
| Route table | `src/server.c` | Add the path and its methods to `KNOWN_ROUTES[]` (this gives correct `405` + `Allow`). |
| Handler | `src/server.c` | Add the handler near similar handlers. Check every length and number from the request. Return `400` for bad input. |
| State / logic | `src/display.c`, `src/draw.c`, `src/renderer.c`, `src/audio.c` + header in `include/` | Put logic in the module that owns it, not in `server.c`. |
| Draw op | `src/draw.c` | New op or field: parse, check range, render. |
| Icon / sound | `src/draw.c` `BUILTIN_ICONS[]`, `src/audio.c` | Names must agree with `examples/skills/markee-status/scripts/update_status.py` `STATES`. |
| Pixel shape / case | `src/renderer.c` `PIXEL_SHAPE_NAMES[]` | Also add to all three completion files. |
| CLI subcommand | `src/cli.c`, `include/cli.h` | Follow the existing subcommands. Exit non-zero on failure. |
| Server option | `src/main.c`, `src/config.c`/`include/config.h` | Also the `config.ini` key, if it is a setting. |
| `/info` | `src/server.c` | Add new state to `GET /info` if a client needs to read it. |
| Web UI | `src/webui.c` | Only if the playground must show the feature. |
| Tests | `tests/test_api.c` | Add or extend a `static void test_*` function and call it from `main`. Test good input, bad input (`400`), wrong method (`405`). |
| Fuzz | `tests/fuzz/` | If you add a new parser. |
| API docs | `docs/API.md` | Row in "Endpoint reference at a glance", a section with request/response examples, and a "Contents" link. |
| README | `README.md` | Feature list, CLI subcommand table, `curl` examples if useful. |
| Man page | `docs/markee.1` | Options, subcommands, endpoint list. |
| Completions | `completions/markee.bash`, `completions/_markee`, `completions/markee.fish` | New subcommands, options and values. All three must agree. |
| MCP server | `examples/mcp_server.py` | Add a tool in `TOOLS` if an AI agent can use the feature. |
| Examples | `docs/examples.md`, `examples/lua/*.lua` (built-in applets), `examples/*.py` | Only if useful. A new built-in applet also needs `include/programs.h`, `src/programs.c` and `LUA_PROGS` in the `Makefile`. |

## 3. Verify

Run all of these. All must pass before you say the work is complete:

```bash
make WARN_FLAGS="-Wall -Wextra -Wpedantic -Werror" all test_api
make test
make sanitize
python3 -m py_compile examples/*.py
bash -n completions/markee.bash
```

If the change touches a parser, also run `make fuzz-smoke`.

If a markee display is running, try the endpoint with `curl` (or the markee MCP
tools) and show the result to the user.

## 4. Report

List the files you changed, one line each. Name any item from the table that
you did not do, and say why.
