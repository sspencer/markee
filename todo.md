# Audit Todo

Generated from `/ponytail-audit` on `markee`. Items are worked top-to-bottom and checked off as each fix is committed.

## Must fix

- [x] **1. Heap buffer overflow in chunked HTTP uploads** (`src/server.c:L356-386`) — Guard `chunk_size` against unsigned wrap-around, `ERANGE`, and trailing junk in `read_chunked_body()`.
- [x] **2. Server shutdown frees memory while client threads are still running** (`src/server.c:L2121-2131, L2233-2246`, `src/main.c:L623-625`) — Track active client sockets, shut them down in `server_stop()`, and wait until `active_clients == 0` before freeing `srv`.
- [x] **3. Monochrome recording writes to freed memory when recording stops** (`src/display.c:L637-649`) — Apply `apply_monochrome_buffer()` before unlocking `disp->lock` in `record_maybe_capture()`.
- [x] **4. Auth token is set after the server is already accepting requests** (`src/main.c:L426-435`, `src/server.c:L2206-2227`) — Pass auth token before starting `accept_thread` and synchronize `auth_token` access.
- [x] **5. Huge `/draw` coordinates freeze the display and overflow signed integers** (`src/draw.c:L552-573, L620-624`, `src/json.c:L422-426`) — Bounds-check `json_as_int()`, clip lines to display bounds before Bresenham, and use `int64_t` for `x + w` clipping math.
- [x] **6. `NaN` numbers bypass range checks and produce broken JSON** (`src/server.c:L974-983, L1125-1134, L1593-1603`, `src/main.c:L49-57, L357`, `src/ini.c:L195, L232, L288`) — Reject `NaN`/non-finite floats in all CLI, INI, and HTTP range checks.
- [x] **7. Headless mode clock drifts slower than real time** (`src/main.c:L465-475`) — Drive headless `display_tick()` time from `clock_gettime(CLOCK_MONOTONIC)`.
- [x] **8. Saving window position can wipe `config.ini` on error** (`src/ini.c:L389-460`) — Abort if reading an existing config fails, and write atomically via temp file + `rename()`.
- [x] **9. Dragging a borderless window fires fake click events** (`src/renderer.c:L396-475`) — Compare screen-space coordinates in `renderer_poll_click()` so dragging never emits a click/bezel event.
- [x] **10. Active transitions bleed into later clears and frame writes** (`src/display.c:L757-867, L1202-1236`) — Cancel active transition state on direct writes, GIF loads, demo toggles, and notification restores.
- [x] **11. Standalone macOS app bundle crashes on launch on Apple Silicon** (`packaging/build-macos-app.sh:L45-55`) — Ad-hoc re-sign the bundled dylib and executable with `codesign --force --sign -` after `install_name_tool`.

## Should fix

- [x] **12. Chunked HTTP parsing and concurrent display/HTTP paths lack tests** (`tests/test_api.c`) — Add tests for chunked transfer (including overflow rejection), concurrent monochrome recording + ticking, and `server_stop()` with an active SSE/Keep-Alive client.
- [x] **13. `POST /draw` blocks the 60 Hz display while decoding PNG and GIF images** (`src/draw.c:L1713-1775`) — Snapshot `disp->pixels` under a short lock, run draw/decoding unlocked, and lock only to commit.
- [ ] **14. `GET /events` can silently drop events while advancing `last_id`** (`src/server.c:L1902-1923`) — Allocate `128 + n * 256` bytes and bound `elen` safely so no returned event is dropped.
- [ ] **15. CLI client swallows `--sound` errors and breaks JSON on control characters** (`src/cli.c:L55-78, L346-363, L476-482`) — Share `json_escape()` in `json.h`/`json.c`, propagate `/alert` failure in `say`, and validate numeric CLI flags.
- [ ] **16. Homebrew formula has wrong repo URL and placeholder SHA256** (`packaging/markee.rb:L3-5`) — Fix GitHub repo URL to `sspencer/markee` and add clear release stamping / remove broken URL mismatch.
- [ ] **17. `handle_request` and `exec_single_op_buf` each combine too many jobs** (`src/server.c:L696-2033`, `src/draw.c:L980-1667`) — Split `handle_request()` into static endpoint handlers and extract large draw ops into focused static helpers.
- [ ] **18. Unused wrappers, dead palette code, and repeated boilerplate** (`src/display.c`, `src/gif.c`, `src/renderer.c`, `src/audio.c`, `include/config.h`) — Delete unused wrappers/macros/dead ramp, use `goto fail` in `display_init()`, extract PCM finish helper in `audio.c`, and deduplicate `has_png_magic` / `parse_resolution`.

## Nice to have

- [ ] **19. Monochrome filter runs `powf()` three times per pixel at 60 Hz** (`src/display.c:L26-70`) — Add a precomputed 4096-entry linear-to-sRGB lookup table.
- [ ] **20. Demo mode allocates and frees a full frame buffer 60 times a second** (`src/display.c:L1597-1661`) — Reuse a pre-allocated `demo_buf` on `MarkeeDisplay`.
