#define _POSIX_C_SOURCE 200809L

#include <ctype.h>
#include <math.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

#include "activity.h"
#include "appq.h"
#include "audio.h"
#include "cli.h"
#include "config.h"
#include "display.h"
#include "draw.h"
#include "ini.h"
#include "ipc.h"
#include "keychain.h"
#include "log.h"
#include "mdns.h"
#include "platform_win.h"
#include "programs.h"
#include "renderer.h"
#include "server.h"
#include "commands.h"
#include "tray.h"
#include "url.h"
#ifdef __APPLE__
#include "macos_ui.h"
#endif

static atomic_bool g_quit = false;

static void on_signal(int sig) {
    (void)sig;
    atomic_store(&g_quit, true);
}

static bool parse_zoom(const char *s, float *out_zoom) {
    if (!s || !*s || !out_zoom) return false;
    char *end = NULL;
    float z = strtof(s, &end);
    if (end == s || *end != '\0' || !(z >= MARKEE_MIN_ZOOM && z <= MARKEE_MAX_ZOOM)) return false;
    *out_zoom = z;
    return true;
}

/* Strict TCP port parser: whole string must be an integer 0..65535 (0 = ephemeral). */
static bool parse_port(const char *s, uint16_t *out_port) {
    if (!s || !*s || !out_port) return false;
    char *end = NULL;
    long p = strtol(s, &end, 10);
    if (end == s || *end != '\0' || p < 0 || p > 65535) return false;
    *out_port = (uint16_t)p;
    return true;
}

static bool parse_dpi(const char *s, float *out_dpi) {
    if (!s || !*s || !out_dpi) return false;
    char *end = NULL;
    float d = strtof(s, &end);
    if (end == s || *end != '\0' || !(d > 0.0f) || d > 10000.0f) return false;
    *out_dpi = d;
    return true;
}

static void print_usage(const char *prog) {
    printf("Usage: %s [options] [markee://URL]\n\n"
           "Simulated 24-bit RGB LED matrix display (default %dx%d, 6.35\" wide, 60 Hz)\n"
           "with an HTTP/TCP socket API for PNG and raw RGB frame I/O.\n"
           "A markee://URL argument runs that link (see docs/URL-SCHEME.md): it is handed to\n"
           "the markee already running on the port, or runs once this one's window is up.\n\n"
           "Options:\n"
           "  -r, --resolution <WxH>  LED matrix resolution in pixels (default: %dx%d,\n"
           "                          range: %d..%d per axis, e.g. 128x32, 64x64)\n"
           "  -z, --zoom <factor>     Display zoom multiplier (default: %.1f,\n"
           "                          range: %.1f..%.1f, e.g. 0.5, 1.5, 2.0)\n"
           "      --square            Render each LED pixel as a square (default)\n"
           "      --circle            Render each LED pixel as a circle\n"
           "  -s, --shape <style>     Pixel style (default: square):\n"
           "                          square, circle, smd, bulb, lcd, vfd, incandescent,\n"
           "                          plasma, crt, flipdot\n"
           "  -m, --monochrome <hex>  Apply BT.709 perceptual monochrome filter (e.g. #00ff00,\n"
           "                          #ffbf00, amber, red, green, or 'accent' on macOS)\n"
           "  -H, --host <addr>       Bind address: IPv4, IPv6, or hostname (default: %s)\n"
           "  -p, --port <port>       TCP port to listen on (default: %d, or MARKEE_PORT)\n"
           "      --token <secret>    Require Bearer token auth (or MARKEE_TOKEN env var)\n"
           "      --label <name>      Preferred machine/sender label (or MARKEE_LABEL / config.ini;\n"
           "                          also used as default mDNS name with --advertise)\n"
           "      --advertise[=NAME]  Broadcast on the LAN via mDNS/Bonjour (_markee._tcp.local.);\n"
           "                          defaults --host to 0.0.0.0 unless -H is given\n"
           "                          (aliases: --bonjour, --mdns; --no-advertise disables)\n"
           "      --advertise-name N  Custom mDNS/Bonjour display name (implies --advertise)\n"
           "      --dpi <value>       Override monitor logical DPI for physical sizing\n"
           "      --always-on-top     Keep the GUI window above other windows (alias: --topmost)\n"
           "      --borderless        Floating widget mode: hide titlebar, transparent background,\n"
           "                          click-and-drag enclosure to move (alias: --frameless)\n"
           "      --position <pos>    Initial window position: compass direction (nw, n, ne, w,\n"
           "                          c, e, sw, s, se), edge/corner name (top-left, top, left,\n"
           "                          center, right, bottom-right, ...), or coordinates X,Y\n"
           "                          (negative values inset from right/bottom, e.g. -10,10;\n"
           "                          either axis may be 'center', e.g. center,-20). Alias: --pos\n"
           "      --corner <place>    Alias for named --position anchors (nw, n, ne, w, c, e,\n"
           "                          sw, s, se, top-left, top, left, center, right, bottom, ...)\n"
           "      --case <theme>      Enclosure color theme: white, charcoal, orange, retro, auto\n"
           "                          (default: white; 'auto' follows macOS Light/Dark mode)\n"
           "      --idle-dim <sec>    Dim GUI brightness after N seconds with no API writes\n"
           "      --idle-brightness <0..100>  Dimmed brightness level for --idle-dim (default: 20)\n"
           "      --no-wake-on-draw   Do not report OS user activity / reset screensaver on draw events\n"
           "      --demo              Start with the built-in demo animation (default: blank)\n"
           "      --mute              Disable alert sound playback (alias: --no-audio)\n"
           "      --headless          Run API server only without opening a GUI window\n"
           "      --fake-time         Freeze the clock; animations and applets advance only\n"
           "                          via POST /debug/tick?ms=N (for tests)\n"
           "      --log-debug         Log HTTP, IPC, app-queue and Lua traces to stderr\n"
           "                          (or set MARKEE_LOG=debug)\n"
           "      --config <path>     Load defaults from an INI config file (default:\n"
           "                          ~/.config/markee/config.ini if present)\n"
           "      --no-config         Ignore ~/.config/markee/config.ini\n",
           prog,
           MARKEE_DEFAULT_WIDTH, MARKEE_DEFAULT_HEIGHT,
           MARKEE_DEFAULT_WIDTH, MARKEE_DEFAULT_HEIGHT,
           MARKEE_MIN_DIM, MARKEE_MAX_DIM,
           MARKEE_DEFAULT_ZOOM, MARKEE_MIN_ZOOM, MARKEE_MAX_ZOOM,
           MARKEE_DEFAULT_HOST, MARKEE_DEFAULT_PORT);
    printf("      --layer-shell[=LAYER]\n"
           "                          Linux/Wayland: put the display on a desktop layer surface\n"
           "                          (background, bottom (default), top, overlay) instead of a\n"
           "                          window; placed with --position/--corner\n"
           "      --all-spaces        macOS: show the display on all Spaces and over full-screen apps\n"
           "      --pin-to-desktop    macOS: pin the display to desktop level behind normal windows\n"
           "      --hide-from-capture macOS: hide the display from screen sharing and screenshots\n"
           "      --click-through     macOS: pass mouse clicks through the display (hold Option to interact)\n"
           "      --no-snap-to-edges  macOS: disable magnetic screen-edge snapping when dragging\n"
           "      --dark-mode-brightness <0..100>\n"
           "                          macOS: cap LED brightness while in Dark Mode (0 = disabled)\n"
           "      --global-hotkeys    macOS: enable global shortcuts (Ctrl+Opt+M/G/Space/C)\n"
           "      --no-tray           Do not show a tray / menu bar icon (Linux StatusNotifierItem,\n"
           "                          macOS menu bar; --tray re-enables it over config.ini)\n"
           "      --no-dock           macOS: hide the Dock icon (menu-bar-only mode; --dock re-enables)\n"
           "      --no-live-dock-icon macOS: use static app icon instead of live LED preview in Dock\n"
           "      --save-position     Remember the window position on exit and reopen there\n"
           "                          ($XDG_STATE_HOME/markee/state.ini)\n"
           "  -h, --help              Show this help message and exit\n\n");

    printf("Keyboard shortcuts (GUI mode):\n"
           "  1 / 2 / 3               Preview alert sounds (ding, chime, bell)\n"
           "  C                       Clear display\n"
           "  D                       Toggle built-in demo animation\n"
           "  K                       Cycle enclosure case color theme\n"
           "  M                       Toggle monochrome filter on/off (default amber #ffbf00)\n"
           "  P / Shift+P             Cycle pixel style forward / backward (see --shape)\n"
           "  R                       Start/stop recording animated GIF (saves recording.gif)\n"
           "  T                       Toggle always-on-top window mode\n"
           "  F12                     Save current frame to snapshot.png\n"
           "  SPACE / ENTER           Emit an 'action' button event on GET /events\n"
           "  + / -                   Adjust brightness (+/- 10%%)\n"
           "  Q / ESC                 Quit\n"
           "  (Letter, number and F12 shortcuts are ignored while Ctrl, Cmd or Alt is held.)\n\n"
           "Client subcommands (talk to a running markee server):\n"
           "  %s say <text> [--color C] [--bg C] [--font F] [--scroll] [--speed PX/S]\n"
           "        [--transition T [--transition-ms MS]] [--sound S|--chime|--ding|--bell] [--volume 0..100]\n"
           "  %s notify <text> [--ttl S] [--color C] [--bg C] [--border C] [--font F] [--sound S]\n"
           "  %s gif <file.gif> [--fill C] [--fit crop|contain|stretch] [--speed S] [--loop N]\n"
           "  %s timer <duration> [--color C] [--bg C] [--no-bar] [--sound S]   # e.g. 25m, 90s, 1h30m\n"
           "  %s clock [--color C] [--bg C] [--format 24h|24hm|12h|12hm]\n"
           "  %s alert [ding|chime|bell] [--volume 0..100]\n"
           "  %s draw [ops.json|-|'[...]'] [--transition T [--transition-ms MS]]   # raw /draw ops; stdin when piped\n"
           "  %s clear | info\n"
           "  %s demo [on|off]   # start (default) or stop the built-in demo animation\n"
           "  %s run [demo|clock|weather] [--city NAME] [--units c|f] [--24h|--12h]   # built-in program; no name lists them\n"
           "  %s discover [--timeout MS] [--json]   # find mDNS/Bonjour markee displays on LAN\n"
           "  %s claude-hook [--mute] [--speed PX/S] [--max-chars N] [--clear-after S]  # Claude Code hook (stdin JSON)\n"
           "  %s codex-hook [--mute] [--speed PX/S] [--max-chars N] [--clear-after S]  # OpenAI Codex hook (stdin JSON)\n"
           "  %s antigravity-hook [--mute] [--speed PX/S] [--max-chars N] [--clear-after S]  # Antigravity hook (stdin JSON)\n"
           "  (all accept -H/--host, -p/--port, --token, --label, --no-label, --discover[=NAME],\n"
           "   or MARKEE_HOST=auto, MARKEE_PORT, MARKEE_TOKEN, MARKEE_LABEL; else config.ini)\n\n"
           "Examples:\n"
           "  %s                           # Default 72x16 square LEDs at 1.0x zoom\n"
           "  %s --circle --zoom 2         # 72x16 circular LEDs at 2x size\n"
           "  %s -m \"#ffbf00\"              # Monochrome amber phosphor filter\n"
           "  %s -r 128x32 -z 0.75         # Custom 128x32 LED matrix at 0.75x zoom\n",
           prog, prog, prog, prog, prog, prog, prog, prog, prog, prog, prog,
           prog, prog, prog, prog, prog, prog, prog);
}

/* A shortcut press with no Ctrl/Cmd/Alt held, so Ctrl-S, Cmd-C and the like never trigger markee actions. */
static bool hotkey(int key) {
    return renderer_key_pressed(key) &&
           !renderer_key_down(MK_KEY_LEFT_CONTROL) && !renderer_key_down(MK_KEY_RIGHT_CONTROL) &&
           !renderer_key_down(MK_KEY_LEFT_SUPER) && !renderer_key_down(MK_KEY_RIGHT_SUPER) &&
           !renderer_key_down(MK_KEY_LEFT_ALT) && !renderer_key_down(MK_KEY_RIGHT_ALT);
}

static void save_snapshot_png(MarkeeDisplay *disp, const char *filename) {
    uint8_t *png = NULL;
    size_t len = 0;
    if (display_encode_png(disp, &png, &len) != MARKEE_OK) {
        fprintf(stderr, "Failed to encode snapshot PNG\n");
        return;
    }
    FILE *fp = fopen(filename, "wb");
    if (!fp) {
        perror("fopen");
        display_free_buffer(png);
        return;
    }
    if (fwrite(png, 1, len, fp) == len) {
        printf("Saved %s (%zu bytes)\n", filename, len);
    } else {
        fprintf(stderr, "Failed writing %s\n", filename);
    }
    fclose(fp);
    display_free_buffer(png);
}

/* What the keyboard shortcuts and the macOS menus act on. */
typedef struct {
    const char *config_path;
    MarkeeLayout *layout;
    MarkeeDisplay *display;
    MarkeeAudio *audio;
    bool *always_on_top;
    bool *all_spaces;
    bool *pin_to_desktop;
    bool *hide_from_capture;
    bool *click_through;
    bool *snap_to_edges;
    bool *global_hotkeys;
    uint8_t *dark_mode_brightness;
    bool *save_position;
    bool *show_tray;
    bool *show_dock;
    bool *live_dock_icon;
    bool borderless;
    bool native_app;
    bool *mono_accent;
    MarkeeColor *mono_color;
} AppContext;

/* Write the live look (shape, monochrome, case, window level) to config.ini as the new defaults. */
static bool save_display_defaults(AppContext *app) {
    const char *path = app->config_path;
    if (!path || !*path) {
        fprintf(stderr, "No config file to save to (--no-config)\n");
        return false;
    }
    bool en = false;
    uint8_t r = 0, g = 0, b = 0;
    display_get_monochrome(app->display, &en, &r, &g, &b);
    char mono[16];
    if (en && app->mono_accent && *app->mono_accent) {
        snprintf(mono, sizeof(mono), "accent");
    } else if (en) {
        snprintf(mono, sizeof(mono), "#%02x%02x%02x", r, g, b);
    } else {
        snprintf(mono, sizeof(mono), "off");
    }
    char err[512] = {0};
    bool ok =
        markee_config_set_key(path, "display", "shape", renderer_pixel_shape_name(app->layout->pixel_shape),
                              NULL, err, sizeof(err)) &&
        markee_config_set_key(path, "display", "monochrome", mono, NULL, err, sizeof(err)) &&
        markee_config_set_key(path, "window", "case", renderer_case_theme_name(app->layout->case_theme),
                              NULL, err, sizeof(err)) &&
        markee_config_set_key(path, "window", "always_on_top", *app->always_on_top ? "true" : "false",
                              NULL, err, sizeof(err)) &&
        markee_config_set_key(path, "window", "all_spaces", *app->all_spaces ? "true" : "false",
                              NULL, err, sizeof(err)) &&
        markee_config_set_key(path, "window", "pin_to_desktop", *app->pin_to_desktop ? "true" : "false",
                              NULL, err, sizeof(err)) &&
        markee_config_set_key(path, "window", "hide_from_capture", *app->hide_from_capture ? "true" : "false",
                              NULL, err, sizeof(err)) &&
        markee_config_set_key(path, "window", "click_through", *app->click_through ? "true" : "false",
                              NULL, err, sizeof(err));
    if (ok) {
        printf("Saved display settings to %s\n", path);
    } else {
        fprintf(stderr, "Failed to save display settings to %s: %s\n", path, err[0] ? err : "write error");
    }
    return ok;
}

static bool run_command(MarkeeCommand cmd, int arg, void *user) {
    AppContext *app = user;
    MarkeeDisplay *display = app->display;
    bool ok = true;
    switch (cmd) {
        case MARKEE_CMD_ACTION:
            display_push_event(display, MARKEE_EVT_BUTTON, -1, -1, "action");
            break;
        case MARKEE_CMD_SOUND:
            audio_trigger(app->audio, arg, 100);
            break;
        case MARKEE_CMD_CLEAR:
            display_clear(display, true);
            break;
        case MARKEE_CMD_RUN:
            if (display_get_program(display) == arg) display_clear(display, true);
            else ok = programs_run(display, arg, NULL);
            break;
        case MARKEE_CMD_DEMO: {
            bool next = !display_is_demo_active(display);
            display_set_demo(display, next);
            printf("demo = %s\n", next ? "true" : "false");
            break;
        }
        case MARKEE_CMD_CASE:
            app->layout->case_theme = (arg >= 0 && arg < MARKEE_CASE_COUNT)
                                          ? (MarkeeCaseTheme)arg
                                          : (MarkeeCaseTheme)((app->layout->case_theme + 1) % MARKEE_CASE_COUNT);
            printf("case = %s\n", renderer_case_theme_name(app->layout->case_theme));
            break;
        case MARKEE_CMD_MONO: {
            bool en = false;
            uint8_t mr = 0, mg = 0, mb = 0;
            display_get_monochrome(display, &en, &mr, &mg, &mb);
            if (en) {
                display_set_monochrome(display, false, 0, 0, 0);
                printf("monochrome = off\n");
            } else {
                if (mr == 0 && mg == 0 && mb == 0) {
                    mr = app->mono_color->r;
                    mg = app->mono_color->g;
                    mb = app->mono_color->b;
                }
                display_set_monochrome(display, true, mr, mg, mb);
                printf("monochrome = #%02x%02x%02x\n", mr, mg, mb);
            }
            break;
        }
        case MARKEE_CMD_SHAPE:
            if (arg >= 0 && arg < MARKEE_PIXEL_COUNT) {
                app->layout->pixel_shape = (MarkeePixelShape)arg;
            } else if (arg == -2) {
                app->layout->pixel_shape =
                    (MarkeePixelShape)((app->layout->pixel_shape + MARKEE_PIXEL_COUNT - 1) % MARKEE_PIXEL_COUNT);
            } else {
                app->layout->pixel_shape = (MarkeePixelShape)((app->layout->pixel_shape + 1) % MARKEE_PIXEL_COUNT);
            }
            printf("shape = %s\n", renderer_pixel_shape_name(app->layout->pixel_shape));
            break;
        case MARKEE_CMD_RECORD: {
            bool rec_active = false;
            display_get_record_status(display, &rec_active, NULL, NULL, NULL);
            if (!rec_active) {
                display_record_start(display, 15, 300);
#ifdef __APPLE__
                macos_ui_update_status_item(true);
#endif
                printf("Recording started (press R again to save recording.gif)\n");
            } else {
                uint8_t *gif = NULL;
                size_t glen = 0;
                if (display_record_stop(display, &gif, &glen)) {
#ifdef __APPLE__
                    macos_ui_update_status_item(false);
                    if (app->native_app || arg == 1) {
                        (void)macos_ui_save_gif_panel(gif, glen);
                    } else
#endif
                    {
                        FILE *fp = fopen("recording.gif", "wb");
                        if (fp) {
                            fwrite(gif, 1, glen, fp);
                            fclose(fp);
                            printf("Saved recording.gif (%zu bytes)\n", glen);
                        }
                    }
                    free(gif);
                }
            }
            break;
        }
        case MARKEE_CMD_SNAPSHOT:
#ifdef __APPLE__
            if (app->native_app || arg == 1) {
                (void)macos_ui_save_snapshot_panel();
            } else
#endif
            {
                save_snapshot_png(display, "snapshot.png");
            }
            break;
        case MARKEE_CMD_ON_TOP:
            *app->always_on_top = !*app->always_on_top;
            if (*app->always_on_top) *app->pin_to_desktop = false;
            renderer_set_always_on_top(*app->always_on_top);
#ifdef __APPLE__
            macos_ui_apply_window_behavior(*app->always_on_top, *app->all_spaces,
                                           *app->pin_to_desktop, app->borderless);
#endif
            printf("always_on_top = %s\n", *app->always_on_top ? "true" : "false");
            break;
        case MARKEE_CMD_ALL_SPACES:
            *app->all_spaces = !*app->all_spaces;
#ifdef __APPLE__
            macos_ui_apply_window_behavior(*app->always_on_top, *app->all_spaces,
                                           *app->pin_to_desktop, app->borderless);
#endif
            printf("all_spaces = %s\n", *app->all_spaces ? "true" : "false");
            break;
        case MARKEE_CMD_PIN_TO_DESKTOP:
            *app->pin_to_desktop = !*app->pin_to_desktop;
            if (*app->pin_to_desktop) {
                *app->always_on_top = false;
                renderer_set_always_on_top(false);
            }
#ifdef __APPLE__
            macos_ui_apply_window_behavior(*app->always_on_top, *app->all_spaces,
                                           *app->pin_to_desktop, app->borderless);
#endif
            printf("pin_to_desktop = %s\n", *app->pin_to_desktop ? "true" : "false");
            break;
        case MARKEE_CMD_HIDE_CAPTURE:
            *app->hide_from_capture = !*app->hide_from_capture;
#ifdef __APPLE__
            macos_ui_apply_privacy_and_input(*app->hide_from_capture, *app->click_through);
#endif
            printf("hide_from_capture = %s\n", *app->hide_from_capture ? "true" : "false");
            break;
        case MARKEE_CMD_CLICK_THROUGH:
            *app->click_through = !*app->click_through;
#ifdef __APPLE__
            macos_ui_apply_privacy_and_input(*app->hide_from_capture, *app->click_through);
#endif
            printf("click_through = %s\n", *app->click_through ? "true" : "false");
            break;
        case MARKEE_CMD_TOGGLE_VISIBILITY:
#ifdef __APPLE__
            macos_ui_toggle_display_visibility();
#endif
            break;
        case MARKEE_CMD_COPY_FRAME:
#ifdef __APPLE__
            ok = macos_ui_copy_frame();
#endif
            break;
        case MARKEE_CMD_PASTE:
#ifdef __APPLE__
            ok = macos_ui_paste_clipboard();
#endif
            break;
        case MARKEE_CMD_BRIGHTER: {
            uint8_t b = display_get_brightness(display);
            uint8_t next = b > 90 ? 100 : (uint8_t)(b + 10);
            display_set_brightness(display, next);
            printf("brightness = %u\n", (unsigned)next);
            break;
        }
        case MARKEE_CMD_DIMMER: {
            uint8_t b = display_get_brightness(display);
            uint8_t next = b < 10 ? 0 : (uint8_t)(b - 10);
            display_set_brightness(display, next);
            printf("brightness = %u\n", (unsigned)next);
            break;
        }
        case MARKEE_CMD_SAVE_DEFAULTS:
            ok = save_display_defaults(app);
            break;
    }
    fflush(stdout);
    return ok;
}

/* Runs actions queued by the server, control socket and tray (appq.h) on the main thread.
 * In --headless mode app->layout is NULL and window-only actions are refused. */
static bool handle_app_action(const AppqAction *a, char *err, size_t err_size, void *user) {
    AppContext *app = user;
    markee_log_debug("appq", "dispatch kind=%d str=%s", (int)a->kind, a->str ? a->str : "");
    switch (a->kind) {
        case APPQ_URL: {
            MarkeeUrlTarget target = {
                .display = app->display,
                .audio = app->audio,
                .layout = app->layout,
                .mono_color = app->mono_color,
            };
            bool ok = markee_url_dispatch(a->str ? a->str : "", &target, err, err_size);
            if (!ok) fprintf(stderr, "URL error (%s): %s\n", a->str ? a->str : "", err[0] ? err : "invalid URL");
            return ok;
        }
        case APPQ_COMMAND:
            if (!app->layout) {
                snprintf(err, err_size, "no window (--headless)");
                return false;
            }
            return run_command((MarkeeCommand)a->cmd, a->arg, app);
        case APPQ_RAISE:
            if (app->layout && !renderer_is_layer_shell()) {
                mk_win_set_focused();
            }
            return true;
        case APPQ_QUIT:
            atomic_store(&g_quit, true);
            return true;
    }
    snprintf(err, err_size, "unknown action");
    return false;
}

/* Another markee already owns this port's control socket: hand the launch over to it, either
 * the markee:// link it was opened with or a request to raise its window. */
static int hand_off_to_running_instance(const char *ipc_path, uint16_t port, const char *open_url) {
    markee_log_debug("ipc", "handoff port=%u socket=%s url=%s",
                     (unsigned)port, ipc_path ? ipc_path : "", open_url ? open_url : "(raise)");
    char body[512] = {0};
    if (open_url) {
        int st = ipc_request(ipc_path, "POST", "/url", "text/plain", open_url, strlen(open_url),
                             body, sizeof(body));
        if (st == 200) return 0;
        if (st == 0) {
            fprintf(stderr, "markee: the running instance on port %u does not answer on %s\n",
                    (unsigned)port, ipc_path);
        } else {
            fprintf(stderr, "URL error (%s): HTTP %d %s\n", open_url, st, body);
        }
        return 1;
    }
    int status = ipc_request(ipc_path, "POST", "/window/raise", NULL, NULL, 0, body, sizeof(body));
    if (status == 0) {
        fprintf(stderr, "markee is already running on port %u, but its control socket %s does not answer\n",
                (unsigned)port, ipc_path);
        return 1;
    }
    if (status != 200) {
        fprintf(stderr, "markee is already running on port %u (raising its window failed: HTTP %d %s)\n",
                (unsigned)port, status, body);
        return 1;
    }
    printf("markee is already running on port %u; raised its window.\n", (unsigned)port);
    return 0;
}

#if defined(__APPLE__) || defined(__linux__)
static void get_app_state(MarkeeAppState *s, void *user) {
    AppContext *app = user;
    s->shape = app->layout->pixel_shape;
    s->case_theme = app->layout->case_theme;
    s->on_top = *app->always_on_top;
    s->all_spaces = *app->all_spaces;
    s->pin_to_desktop = *app->pin_to_desktop;
    s->hide_from_capture = *app->hide_from_capture;
    s->click_through = *app->click_through;
    display_get_monochrome(app->display, &s->mono, &s->mono_r, &s->mono_g, &s->mono_b);
    if (!s->mono) {  /* the tint M would turn on */
        s->mono_r = app->mono_color->r;
        s->mono_g = app->mono_color->g;
        s->mono_b = app->mono_color->b;
    }
    s->demo = display_is_demo_active(app->display);
    s->program = display_get_program(app->display);
    display_get_record_status(app->display, &s->recording, NULL, NULL, NULL);
}
#endif

#ifdef __APPLE__

/* Called by the Settings window after it saves a key: apply what can change without a restart. */
static void apply_live_setting(const char *key, void *user) {
    AppContext *app = user;
    MarkeeConfig c;
    markee_config_defaults(&c);
    (void)markee_config_load_file(app->config_path, &c, NULL, NULL, 0);
    if (strcmp(key, "shape") == 0) {
        app->layout->pixel_shape = c.pixel_shape;
    } else if (strcmp(key, "case") == 0) {
        app->layout->case_theme = c.case_theme;
    } else if (strcmp(key, "monochrome") == 0) {
        *app->mono_accent = c.mono_accent;
        if (c.mono_enabled && c.mono_accent) {
            macos_ui_get_accent_color(&c.mono_color.r, &c.mono_color.g, &c.mono_color.b);
        }
        if (c.mono_enabled) *app->mono_color = c.mono_color;
        display_set_monochrome(app->display, c.mono_enabled, c.mono_color.r, c.mono_color.g, c.mono_color.b);
    } else if (strcmp(key, "always_on_top") == 0) {
        *app->always_on_top = c.always_on_top;
        if (c.always_on_top) *app->pin_to_desktop = false;
        renderer_set_always_on_top(c.always_on_top);
        macos_ui_apply_window_behavior(*app->always_on_top, *app->all_spaces,
                                       *app->pin_to_desktop, app->borderless);
    } else if (strcmp(key, "all_spaces") == 0) {
        *app->all_spaces = c.all_spaces;
        macos_ui_apply_window_behavior(*app->always_on_top, *app->all_spaces,
                                       *app->pin_to_desktop, app->borderless);
    } else if (strcmp(key, "pin_to_desktop") == 0) {
        *app->pin_to_desktop = c.pin_to_desktop;
        if (c.pin_to_desktop) {
            *app->always_on_top = false;
            renderer_set_always_on_top(false);
        }
        macos_ui_apply_window_behavior(*app->always_on_top, *app->all_spaces,
                                       *app->pin_to_desktop, app->borderless);
    } else if (strcmp(key, "tray") == 0 || strcmp(key, "dock_icon") == 0) {
        *app->show_tray = c.tray;
        *app->show_dock = c.dock_icon;
        macos_ui_apply_app_mode(*app->show_dock, *app->show_tray);
    } else if (strcmp(key, "live_dock_icon") == 0) {
        *app->live_dock_icon = c.live_dock_icon;
        macos_ui_set_live_dock_icon(*app->live_dock_icon);
    } else if (strcmp(key, "hide_from_capture") == 0 || strcmp(key, "click_through") == 0) {
        *app->hide_from_capture = c.hide_from_capture;
        *app->click_through = c.click_through;
        macos_ui_apply_privacy_and_input(*app->hide_from_capture, *app->click_through);
    } else if (strcmp(key, "snap_to_edges") == 0) {
        *app->snap_to_edges = c.snap_to_edges;
    } else if (strcmp(key, "global_hotkeys") == 0) {
        *app->global_hotkeys = c.global_hotkeys;
        macos_ui_set_global_hotkeys(*app->global_hotkeys);
    } else if (strcmp(key, "dark_mode_brightness") == 0) {
        *app->dark_mode_brightness = c.dark_mode_brightness;
    } else if (strcmp(key, "save_position") == 0) {
        *app->save_position = c.save_position;
    }
}

static void handle_open_url(const char *url, void *user) {
    AppContext *app = user;
    MarkeeUrlTarget target = {
        .display = app->display,
        .audio = app->audio,
        .layout = app->layout,
        .mono_color = app->mono_color,
    };
    char err[256] = {0};
    if (!markee_url_dispatch(url, &target, err, sizeof(err))) {
        fprintf(stderr, "URL error (%s): %s\n", url, err[0] ? err : "invalid URL");
    }
}

static float handle_get_zoom(void *user) {
    AppContext *app = user;
    return (app && app->layout) ? app->layout->zoom : MARKEE_DEFAULT_ZOOM;
}

static void handle_set_zoom(float zoom, void *user) {
    AppContext *app = user;
    if (!app || !app->layout) return;
    (void)renderer_set_zoom(app->layout, zoom);
}

static void handle_accent_changed(uint8_t r, uint8_t g, uint8_t b, void *user) {
    AppContext *app = user;
    if (!app || !app->mono_accent || !*app->mono_accent) return;
    app->mono_color->r = r;
    app->mono_color->g = g;
    app->mono_color->b = b;
    bool en = false;
    display_get_monochrome(app->display, &en, NULL, NULL, NULL);
    if (en) {
        display_set_monochrome(app->display, true, r, g, b);
    }
}
#endif

/* Publish window geometry for GET /info; the monitor query runs about once a second. */
static void publish_window_info(MarkeeDisplay *disp, const MarkeeLayout *L, unsigned *frames) {
    MarkeeWindowInfo w;
    display_get_window_info(disp, &w);
    if (!w.valid || (*frames)++ % MARKEE_REFRESH_HZ == 0) {
        int mm = 0;
        mk_win_get_monitor_info(&w.monitor_w, &w.monitor_h, &mm);
        w.monitor_width_mm = mm;
        w.detected_dpi = renderer_detect_dpi(w.monitor_w, mm);
    }
    MkVec2 wp = renderer_is_layer_shell() ? (MkVec2){0.0f, 0.0f} : mk_win_get_position();
    w.valid = true;
    w.window_w = L->window_w;
    w.window_h = L->window_h;
    w.x = (int)roundf(wp.x);
    w.y = (int)roundf(wp.y);
    w.zoom = L->zoom;
    w.dpi = L->dpi;
    w.borderless = L->borderless;
    w.window_id = renderer_is_layer_shell() ? 0u : mk_win_get_window_id();
    w.pixel_shape = (int)L->pixel_shape;
    w.case_theme = (int)L->case_theme;
    display_set_window_info(disp, &w);
}

int main(int argc, char **argv) {
    if (argc >= 2 && cli_is_subcommand(argv[1])) {
        signal(SIGPIPE, SIG_IGN);
        return cli_run(argc, argv);
    }
#ifdef __APPLE__
    macos_ui_prepare_app_cwd();
#endif

    MarkeeConfig cfg;
    markee_config_defaults(&cfg);

    /* Pre-scan for --config / --no-config so config file defaults apply before CLI overrides */
    const char *explicit_config = NULL;
    bool skip_config = false;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--no-config") == 0) {
            skip_config = true;
        } else if (strcmp(argv[i], "--config") == 0 && i + 1 < argc) {
            explicit_config = argv[++i];
        }
    }

    char active_config_path[1024] = {0};
    if (!skip_config) {
        if (explicit_config) {
            snprintf(active_config_path, sizeof(active_config_path), "%s", explicit_config);
            char cerr[512] = {0};
            if (!markee_config_load_file(active_config_path, &cfg, NULL, cerr, sizeof(cerr))) {
                fprintf(stderr, "Config error (%s): %s\n", active_config_path, cerr);
                return 1;
            }
        } else if (markee_config_default_path(active_config_path, sizeof(active_config_path))) {
            bool not_found = false;
            char cerr[512] = {0};
            if (!markee_config_load_file(active_config_path, &cfg, &not_found, cerr, sizeof(cerr)) &&
                !not_found) {
                fprintf(stderr, "Warning: %s (%s)\n", active_config_path, cerr);
            }
        }
    }

    int width = cfg.width;
    int height = cfg.height;
    float zoom = cfg.zoom;
    MarkeePixelShape pixel_shape = cfg.pixel_shape;
    bool mono_enabled = cfg.mono_enabled;
    bool mono_accent = cfg.mono_accent;
    MarkeeColor mono_color = cfg.mono_color;
    const char *host = cfg.host;
    bool host_explicit = cfg.host_set;
    uint16_t port = cfg.port;
    char keychain_token[256] = {0};
    const char *auth_token = cfg.token[0] ? cfg.token : NULL;
    if (!auth_token && !skip_config && !explicit_config &&
        markee_keychain_get_token(keychain_token, sizeof(keychain_token))) {
        auth_token = keychain_token;
    }
    const char *label = cfg.label[0] ? cfg.label : NULL;
    bool advertise = cfg.advertise;
    const char *advertise_name = cfg.advertise_name[0] ? cfg.advertise_name : NULL;
    float override_dpi = cfg.override_dpi;
    bool always_on_top = cfg.always_on_top;
    bool borderless = cfg.borderless;
    bool has_position = cfg.has_position;
    bool center_x = cfg.center_x;
    bool center_y = cfg.center_y;
    bool from_right = cfg.from_right;
    bool from_bottom = cfg.from_bottom;
    int pos_x = cfg.pos_x, pos_y = cfg.pos_y;
    MarkeeWindowCorner corner = cfg.corner;
    MarkeeCaseTheme case_theme = cfg.case_theme;
    double idle_dim_sec = cfg.idle_dim_sec;
    uint8_t idle_brightness = cfg.idle_brightness;
    bool wake_on_draw = cfg.wake_on_draw;
    bool start_demo = cfg.start_demo;
    bool mute = cfg.mute;
    MarkeeProgramOptions prog_opts = {
        .weather_fahrenheit = cfg.weather_fahrenheit,
        .clock_24h = cfg.clock_24h,
        .has_sky_coords = cfg.has_sky_lat && cfg.has_sky_lon,
        .sky_lat = cfg.sky_lat,
        .sky_lon = cfg.sky_lon,
    };
    snprintf(prog_opts.weather_city, sizeof(prog_opts.weather_city), "%s", cfg.weather_city);
    snprintf(prog_opts.uptime_targets, sizeof(prog_opts.uptime_targets), "%s", cfg.uptime_targets);
    snprintf(prog_opts.meeting_ics, sizeof(prog_opts.meeting_ics), "%s", cfg.meeting_ics);
    snprintf(prog_opts.git_repo, sizeof(prog_opts.git_repo), "%s", cfg.git_repo);
    snprintf(prog_opts.git_github, sizeof(prog_opts.git_github), "%s", cfg.git_github);
    snprintf(prog_opts.pr_repo, sizeof(prog_opts.pr_repo), "%s", cfg.pr_repo);
    snprintf(prog_opts.pr_number, sizeof(prog_opts.pr_number), "%s", cfg.pr_number);
    snprintf(prog_opts.log_path, sizeof(prog_opts.log_path), "%s", cfg.log_path);
    snprintf(prog_opts.log_match, sizeof(prog_opts.log_match), "%s", cfg.log_match);
    programs_set_defaults(&prog_opts);
    bool headless = cfg.headless;
    bool fake_time = false;
    const char *env_log = getenv("MARKEE_LOG");
    bool log_debug = (env_log && strcmp(env_log, "debug") == 0);
    bool save_position = cfg.save_position;
    const char *open_url = NULL;
    bool position_from_cli = false;
    bool show_tray = cfg.tray;
    bool show_dock = cfg.dock_icon;
    bool dock_explicit = cfg.dock_icon_set;
    bool live_dock_icon = cfg.live_dock_icon;
    bool all_spaces = cfg.all_spaces;
    bool pin_to_desktop = cfg.pin_to_desktop;
    bool hide_from_capture = cfg.hide_from_capture;
    bool click_through = cfg.click_through;
    bool snap_to_edges = cfg.snap_to_edges;
    bool global_hotkeys = cfg.global_hotkeys;
    uint8_t dark_mode_brightness = cfg.dark_mode_brightness;
    MarkeeLayerShell layer_shell = cfg.layer_shell;

    const char *env_token = getenv("MARKEE_TOKEN");
    if (env_token && *env_token) auth_token = env_token;

    const char *env_label = getenv("MARKEE_LABEL");
    if (env_label && *env_label) label = env_label;

    const char *env_port = getenv("MARKEE_PORT");
    if (env_port && *env_port && !parse_port(env_port, &port)) {
        fprintf(stderr, "Invalid MARKEE_PORT '%s' (expected an integer 0..65535)\n", env_port);
        return 1;
    }

    for (int i = 1; i < argc; i++) {
        if ((strcmp(argv[i], "-r") == 0 || strcmp(argv[i], "--resolution") == 0) && i + 1 < argc) {
            if (!markee_parse_resolution(argv[++i], &width, &height)) {
                fprintf(stderr, "Invalid resolution '%s' (expected WxH, each %d..%d)\n",
                        argv[i], MARKEE_MIN_DIM, MARKEE_MAX_DIM);
                return 1;
            }
        } else if ((strcmp(argv[i], "-z") == 0 || strcmp(argv[i], "--zoom") == 0) && i + 1 < argc) {
            if (!parse_zoom(argv[++i], &zoom)) {
                fprintf(stderr, "Invalid zoom '%s' (expected %.1f..%.1f)\n",
                        argv[i], MARKEE_MIN_ZOOM, MARKEE_MAX_ZOOM);
                return 1;
            }
        } else if (strcmp(argv[i], "--square") == 0) {
            pixel_shape = MARKEE_PIXEL_SQUARE;
        } else if (strcmp(argv[i], "--circle") == 0) {
            pixel_shape = MARKEE_PIXEL_CIRCLE;
        } else if ((strcmp(argv[i], "-s") == 0 || strcmp(argv[i], "--shape") == 0) && i + 1 < argc) {
            if (!renderer_parse_pixel_shape(argv[++i], &pixel_shape)) {
                fprintf(stderr, "Invalid pixel shape '%s' (expected one of:", argv[i]);
                for (int s = 0; s < MARKEE_PIXEL_COUNT; s++) {
                    fprintf(stderr, " %s", renderer_pixel_shape_name((MarkeePixelShape)s));
                }
                fprintf(stderr, ")\n");
                return 1;
            }
        } else if ((strcmp(argv[i], "-m") == 0 || strcmp(argv[i], "--monochrome") == 0 ||
                    strcmp(argv[i], "--mono") == 0) && i + 1 < argc) {
            const char *mval = argv[++i];
            if (strcasecmp(mval, "accent") == 0 || strcasecmp(mval, "system") == 0) {
                mono_accent = true;
                mono_enabled = true;
                mono_color.r = 0;
                mono_color.g = 122;
                mono_color.b = 255;
            } else if (!draw_parse_color_string(mval, &mono_color)) {
                fprintf(stderr, "Invalid monochrome color '%s' (expected #rrggbb, color name, or 'accent')\n",
                        mval);
                return 1;
            } else {
                mono_accent = false;
                mono_enabled = true;
            }
        } else if ((strcmp(argv[i], "-H") == 0 || strcmp(argv[i], "--host") == 0) && i + 1 < argc) {
            host = argv[++i];
            host_explicit = true;
        } else if ((strcmp(argv[i], "-p") == 0 || strcmp(argv[i], "--port") == 0) && i + 1 < argc) {
            if (!parse_port(argv[++i], &port)) {
                fprintf(stderr, "Invalid port '%s' (expected an integer 0..65535)\n", argv[i]);
                return 1;
            }
        } else if (strcmp(argv[i], "--token") == 0 && i + 1 < argc) {
            auth_token = argv[++i];
        } else if (strcmp(argv[i], "--label") == 0 && i + 1 < argc) {
            label = argv[++i];
        } else if (strcmp(argv[i], "--no-label") == 0) {
            label = NULL;
        } else if (strcmp(argv[i], "--advertise") == 0 || strcmp(argv[i], "--bonjour") == 0 ||
                   strcmp(argv[i], "--mdns") == 0) {
            advertise = true;
        } else if (strncmp(argv[i], "--advertise=", 12) == 0) {
            advertise = true;
            advertise_name = argv[i] + 12;
        } else if (strncmp(argv[i], "--bonjour=", 10) == 0) {
            advertise = true;
            advertise_name = argv[i] + 10;
        } else if (strncmp(argv[i], "--mdns=", 7) == 0) {
            advertise = true;
            advertise_name = argv[i] + 7;
        } else if ((strcmp(argv[i], "--advertise-name") == 0 ||
                    strcmp(argv[i], "--bonjour-name") == 0) && i + 1 < argc) {
            advertise = true;
            advertise_name = argv[++i];
        } else if (strcmp(argv[i], "--no-advertise") == 0 ||
                   strcmp(argv[i], "--no-bonjour") == 0) {
            advertise = false;
        } else if (strcmp(argv[i], "--dpi") == 0 && i + 1 < argc) {
            if (!parse_dpi(argv[++i], &override_dpi)) {
                fprintf(stderr, "Invalid DPI value '%s' (expected a positive number)\n", argv[i]);
                return 1;
            }
        } else if (strcmp(argv[i], "--always-on-top") == 0 || strcmp(argv[i], "--topmost") == 0) {
            always_on_top = true;
            pin_to_desktop = false;
        } else if (strcmp(argv[i], "--borderless") == 0 || strcmp(argv[i], "--frameless") == 0) {
            borderless = true;
        } else if (((strcmp(argv[i], "--position") == 0 || strcmp(argv[i], "--pos") == 0) && i + 1 < argc) ||
                   strncmp(argv[i], "--position=", 11) == 0 || strncmp(argv[i], "--pos=", 6) == 0) {
            const char *pval = (strncmp(argv[i], "--position=", 11) == 0)
                                   ? (argv[i] + 11)
                                   : ((strncmp(argv[i], "--pos=", 6) == 0) ? (argv[i] + 6) : argv[++i]);
            MarkeeWindowOpts parsed_pos = {0};
            if (!renderer_parse_position(pval, &parsed_pos)) {
                fprintf(stderr, "Invalid position '%s' (expected nw/n/ne/w/c/e/sw/s/se, top-left/..., or X,Y)\n",
                        pval);
                return 1;
            }
            position_from_cli = true;
            has_position = parsed_pos.has_position;
            center_x = parsed_pos.center_x;
            center_y = parsed_pos.center_y;
            from_right = parsed_pos.from_right;
            from_bottom = parsed_pos.from_bottom;
            pos_x = parsed_pos.pos_x;
            pos_y = parsed_pos.pos_y;
            if (!parsed_pos.has_position) corner = parsed_pos.corner;
        } else if (strcmp(argv[i], "--corner") == 0 && i + 1 < argc) {
            if (!renderer_parse_corner(argv[++i], &corner)) {
                fprintf(stderr, "Invalid corner '%s' (expected nw, n, ne, w, c, e, sw, s, se, top-left, top, left, center, right, bottom, ...)\n",
                        argv[i]);
                return 1;
            }
            position_from_cli = true;
            has_position = false;
            center_x = false;
            center_y = false;
            from_right = false;
            from_bottom = false;
        } else if (strcmp(argv[i], "--case") == 0 && i + 1 < argc) {
            if (!renderer_parse_case_theme(argv[++i], &case_theme)) {
                fprintf(stderr, "Invalid case theme '%s' (expected white, charcoal, orange, retro, or auto)\n",
                        argv[i]);
                return 1;
            }
        } else if (strcmp(argv[i], "--idle-dim") == 0 && i + 1 < argc) {
            char *end = NULL;
            double sec = strtod(argv[++i], &end);
            if (end == argv[i] || *end != '\0' || !(sec >= 0.0 && sec <= 86400.0)) {
                fprintf(stderr, "Invalid --idle-dim '%s' (expected seconds 0..86400)\n", argv[i]);
                return 1;
            }
            idle_dim_sec = sec;
        } else if (strcmp(argv[i], "--idle-brightness") == 0 && i + 1 < argc) {
            char *end = NULL;
            long b = strtol(argv[++i], &end, 10);
            if (end == argv[i] || *end != '\0' || b < 0 || b > 100) {
                fprintf(stderr, "Invalid --idle-brightness '%s' (expected integer 0..100)\n", argv[i]);
                return 1;
            }
            idle_brightness = (uint8_t)b;
        } else if (strcmp(argv[i], "--wake-on-draw") == 0) {
            wake_on_draw = true;
        } else if (strcmp(argv[i], "--no-wake-on-draw") == 0) {
            wake_on_draw = false;
        } else if (strcmp(argv[i], "--demo") == 0) {
            start_demo = true;
        } else if (strcmp(argv[i], "--blank") == 0) {
            start_demo = false;
        } else if (strcmp(argv[i], "--mute") == 0 || strcmp(argv[i], "--no-audio") == 0) {
            mute = true;
        } else if (strcmp(argv[i], "--headless") == 0) {
            headless = true;
        } else if (strcmp(argv[i], "--fake-time") == 0) {
            fake_time = true;
        } else if (strcmp(argv[i], "--log-debug") == 0) {
            log_debug = true;
        } else if (strcmp(argv[i], "--config") == 0 && i + 1 < argc) {
            i++; /* already loaded in pre-scan */
        } else if (strcmp(argv[i], "--no-config") == 0) {
            /* already handled in pre-scan */
        } else if (strcmp(argv[i], "--layer-shell") == 0) {
            if (layer_shell == MARKEE_LAYER_OFF) layer_shell = MARKEE_LAYER_BOTTOM;
        } else if (strncmp(argv[i], "--layer-shell=", 14) == 0) {
            if (!renderer_parse_layer_shell(argv[i] + 14, &layer_shell)) {
                fprintf(stderr, "Invalid layer '%s' (expected background, bottom, top, overlay, or off)\n",
                        argv[i] + 14);
                return 1;
            }
        } else if (strcmp(argv[i], "--no-layer-shell") == 0) {
            layer_shell = MARKEE_LAYER_OFF;
        } else if (strcmp(argv[i], "--tray") == 0) {
            show_tray = true;
        } else if (strcmp(argv[i], "--no-tray") == 0) {
            show_tray = false;
        } else if (strcmp(argv[i], "--dock") == 0) {
            show_dock = true;
            dock_explicit = true;
        } else if (strcmp(argv[i], "--no-dock") == 0) {
            show_dock = false;
            dock_explicit = true;
        } else if (strcmp(argv[i], "--live-dock-icon") == 0) {
            live_dock_icon = true;
        } else if (strcmp(argv[i], "--no-live-dock-icon") == 0) {
            live_dock_icon = false;
        } else if (strcmp(argv[i], "--all-spaces") == 0) {
            all_spaces = true;
        } else if (strcmp(argv[i], "--no-all-spaces") == 0) {
            all_spaces = false;
        } else if (strcmp(argv[i], "--pin-to-desktop") == 0) {
            pin_to_desktop = true;
            always_on_top = false;
        } else if (strcmp(argv[i], "--no-pin-to-desktop") == 0) {
            pin_to_desktop = false;
        } else if (strcmp(argv[i], "--hide-from-capture") == 0) {
            hide_from_capture = true;
        } else if (strcmp(argv[i], "--no-hide-from-capture") == 0) {
            hide_from_capture = false;
        } else if (strcmp(argv[i], "--click-through") == 0) {
            click_through = true;
        } else if (strcmp(argv[i], "--no-click-through") == 0) {
            click_through = false;
        } else if (strcmp(argv[i], "--snap-to-edges") == 0) {
            snap_to_edges = true;
        } else if (strcmp(argv[i], "--no-snap-to-edges") == 0) {
            snap_to_edges = false;
        } else if (strcmp(argv[i], "--global-hotkeys") == 0) {
            global_hotkeys = true;
        } else if (strcmp(argv[i], "--no-global-hotkeys") == 0) {
            global_hotkeys = false;
        } else if (strcmp(argv[i], "--dark-mode-brightness") == 0 && i + 1 < argc) {
            char *end = NULL;
            long b = strtol(argv[++i], &end, 10);
            if (end == argv[i] || *end != '\0' || b < 0 || b > 100) {
                fprintf(stderr, "Invalid --dark-mode-brightness '%s' (expected integer 0..100)\n", argv[i]);
                return 1;
            }
            dark_mode_brightness = (uint8_t)b;
        } else if (strcmp(argv[i], "--save-position") == 0) {
            save_position = true;
        } else if (strcmp(argv[i], "--no-always-on-top") == 0) {
            always_on_top = false;
        } else if (strcmp(argv[i], "--no-borderless") == 0) {
            borderless = false;
        } else if (strncasecmp(argv[i], "markee:", 7) == 0 && !open_url) {
            open_url = argv[i];  /* markee://... link (the desktop entry's %u) */
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_usage(argv[0]);
            return 0;
        } else {
            fprintf(stderr, "Unknown or incomplete argument: %s\n\n", argv[i]);
            print_usage(argv[0]);
            return 1;
        }
    }

    /* save_position: the remembered spot (state.ini) wins over config.ini, but not over a flag. */
    char state_path[1024] = {0};
    if (save_position && markee_state_default_path(port, state_path, sizeof(state_path)) &&
        !position_from_cli) {
        int sx = 0, sy = 0;
        if (markee_state_load_position(state_path, &sx, &sy)) {
            has_position = true;
            center_x = center_y = from_right = from_bottom = false;
            pos_x = sx;
            pos_y = sy;
        }
    }

    signal(SIGPIPE, SIG_IGN);
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    MarkeeDisplay display;
    if (!display_init(&display, width, height, start_demo)) {
        fprintf(stderr, "Failed to initialize %dx%d display state\n", width, height);
        return 1;
    }
    if (log_debug) markee_log_set_debug(true);
    if (fake_time) display_set_fake_time(&display, true);
    if (mono_enabled) {
#ifdef __APPLE__
        if (mono_accent) {
            macos_ui_get_accent_color(&mono_color.r, &mono_color.g, &mono_color.b);
        }
#endif
        display_set_monochrome(&display, true, mono_color.r, mono_color.g, mono_color.b);
    }
    if (idle_dim_sec > 0.0) {
        display_set_idle_dim(&display, idle_dim_sec, idle_brightness);
    }

    MarkeeAudio *audio = audio_create(!mute);
    if (!audio) {
        fprintf(stderr, "Failed to initialize audio state\n");
        display_destroy(&display);
        return 1;
    }

    /* If --advertise is enabled and no explicit host was configured, bind 0.0.0.0 so LAN hosts can connect. */
    if (advertise && !host_explicit && strcmp(host, "127.0.0.1") == 0) {
        host = "0.0.0.0";
    }

    /* Single instance per port: a live control socket means markee already runs there. */
    char ipc_path[108] = {0};
    int ipc_fd = -1;
    bool ipc_owned = false;
    if (port != 0 && ipc_socket_path(port, ipc_path, sizeof(ipc_path))) {
        IpcListenResult lr = ipc_listen(ipc_path, sizeof(ipc_path), &ipc_fd, &ipc_owned);
        if (lr == IPC_LISTEN_IN_USE) {
            audio_destroy(audio);
            display_destroy(&display);
            return hand_off_to_running_instance(ipc_path, port, open_url);
        }
        if (lr != IPC_LISTEN_OK) ipc_path[0] = '\0';
    }

    MarkeeServer *srv = server_start_ex(&display, audio, host, port, auth_token);
    if (!srv) {
        fprintf(stderr, "Failed to start API server on %s:%u\n", host, (unsigned)port);
        if (ipc_fd >= 0) {
            close(ipc_fd);
            if (ipc_owned) unlink(ipc_path);
        }
        audio_destroy(audio);
        display_destroy(&display);
        return 1;
    }
    if (ipc_fd >= 0 && !server_attach_local_socket(srv, ipc_fd, ipc_path, ipc_owned)) {
        close(ipc_fd);
        if (ipc_owned) unlink(ipc_path);
        ipc_path[0] = '\0';
    }
    MarkeeAppQueue *appq = appq_create();
    server_set_app_queue(srv, appq);
    if (open_url) {
        /* Runs on the first frame, once the window is up. */
        AppqAction a = {.kind = APPQ_URL, .str = open_url};
        appq_post(appq, &a);
    }

    uint16_t actual_port = server_get_port(srv);
    markee_log_debug("main", "started %dx%d port=%u headless=%d fake_time=%d ipc=%s",
                     width, height, (unsigned)actual_port, headless ? 1 : 0,
                     fake_time ? 1 : 0, ipc_path[0] ? ipc_path : "(none)");
    MarkeeMdnsAdvertiser *mdns = NULL;
    if (advertise) {
        MarkeeMdnsConfig mcfg = {
            .instance_name = (advertise_name && *advertise_name) ? advertise_name : label,
            .bind_host = host,
            .port = actual_port,
            .width = width,
            .height = height,
            .auth_required = (auth_token && *auth_token)
        };
        mdns = mdns_advertiser_start(&mcfg);
        if (!mdns) {
            fprintf(stderr, "Warning: failed to start mDNS/Bonjour advertiser (UDP port 5353 unavailable)\n");
        }
    }
    const bool is_v6 = strchr(host, ':') != NULL;
    const char *lb = is_v6 ? "[" : "";
    const char *rb = is_v6 ? "]" : "";
    if (mono_enabled) {
        printf("markee (%dx%d, zoom=%.2fx, pixels=%s, monochrome=#%02x%02x%02x) API listening on http://%s%s%s:%u\n",
               width, height, zoom,
               renderer_pixel_shape_name(pixel_shape),
               mono_color.r, mono_color.g, mono_color.b,
               lb, host, rb, (unsigned)actual_port);
    } else {
        printf("markee (%dx%d, zoom=%.2fx, pixels=%s) API listening on http://%s%s%s:%u\n",
               width, height, zoom,
               renderer_pixel_shape_name(pixel_shape),
               lb, host, rb, (unsigned)actual_port);
    }
    printf("  POST /frame   Upload %dx%d PNG (or %zu-byte raw RGB24)\n",
           width, height, display.frame_bytes);
    printf("  GET  /frame   Download displayed %dx%d pixels as PNG (?format=raw for RGB24)\n",
           width, height);
    printf("  POST /animate Upload animated GIF (auto-cropped/centered to %dx%d)\n",
           width, height);
    printf("  POST /draw    Draw JSON ops (clear, pixel, line, rect, oval, polygon, text, image)\n");
    printf("  POST /alert   Play alert sound (/alert/1..3 or ding, chime, bell; GET /alert to list)\n");
    printf("  GET  /info    Device status & capabilities\n");
    printf("  GET  /ui      Built-in Web Playground (open in a browser)\n");
    if (ipc_path[0]) {
        printf("  Control socket %s (local CLI and markee:// links; no token needed)\n", ipc_path);
    }
    if (mdns) {
        printf("  mDNS/Bonjour  Advertising \"%s\" as %s (port %u)\n",
               mdns_advertiser_name(mdns), MARKEE_MDNS_SERVICE_TYPE, (unsigned)actual_port);
        if (strcmp(host, "127.0.0.1") == 0 || strcmp(host, "::1") == 0) {
            printf("  Warning: bound to loopback (%s); other LAN hosts will not be able to connect\n", host);
        }
        if (!auth_token || !*auth_token) {
            printf("  Note: LAN access is open without --token; set --token <secret> on untrusted networks\n");
        }
    }
    fflush(stdout);

    if (pin_to_desktop) always_on_top = false;

    if (headless) {
        AppContext happ = {
            .config_path = active_config_path,
            .layout = NULL,
            .display = &display,
            .audio = audio,
            .always_on_top = &always_on_top,
            .all_spaces = &all_spaces,
            .pin_to_desktop = &pin_to_desktop,
            .hide_from_capture = &hide_from_capture,
            .click_through = &click_through,
            .snap_to_edges = &snap_to_edges,
            .global_hotkeys = &global_hotkeys,
            .dark_mode_brightness = &dark_mode_brightness,
            .save_position = &save_position,
            .show_tray = &show_tray,
            .show_dock = &show_dock,
            .live_dock_icon = &live_dock_icon,
            .borderless = borderless,
            .native_app = false,
            .mono_accent = &mono_accent,
            .mono_color = &mono_color,
        };
        /* No window: publish only the render settings that GET /frame?rendered=1 needs. */
        display_set_window_info(&display, &(MarkeeWindowInfo){
            .zoom = zoom, .dpi = override_dpi, .borderless = borderless,
            .pixel_shape = (int)pixel_shape, .case_theme = (int)case_theme});
        struct timespec ts = {.tv_sec = 0, .tv_nsec = 16666667L}; /* ~60 Hz */
        struct timespec t0 = {0, 0};
        clock_gettime(CLOCK_MONOTONIC, &t0);
        while (!atomic_load(&g_quit)) {
            struct timespec now = {0, 0};
            clock_gettime(CLOCK_MONOTONIC, &now);
            double t = (double)(now.tv_sec - t0.tv_sec) +
                       (double)(now.tv_nsec - t0.tv_nsec) * 1e-9;
            appq_drain(appq, handle_app_action, &happ);
            display_tick(&display, display_clock(&display, t));
            int pending_snd = display_take_pending_alert(&display);
            if (pending_snd > 0) audio_trigger(audio, pending_snd, 100);
            audio_tick(audio);
            nanosleep(&ts, NULL);
        }
    } else {
        uint8_t *frame_buf = malloc(display.frame_bytes);
        if (!frame_buf) {
            fprintf(stderr, "Failed to allocate render buffer\n");
            mdns_advertiser_stop(mdns);
            server_stop(srv);
            appq_destroy(appq);
            audio_destroy(audio);
            display_destroy(&display);
            return 1;
        }

        MarkeeWindowOpts win_opts = {
            .always_on_top = always_on_top,
            .borderless = borderless,
            .has_position = has_position,
            .center_x = center_x,
            .center_y = center_y,
            .from_right = from_right,
            .from_bottom = from_bottom,
            .pos_x = pos_x,
            .pos_y = pos_y,
            .corner = corner,
            .case_theme = case_theme,
            .layer_shell = layer_shell
        };
#ifdef __APPLE__
        macos_ui_register_url_handler();
        renderer_set_system_dark_mode(macos_ui_is_dark_mode());
#endif
        MarkeeLayout layout = renderer_init_window_ex(width, height, zoom, pixel_shape,
                                                      host, actual_port, override_dpi,
                                                      &win_opts);

        AppContext app = {
            .config_path = active_config_path,
            .layout = &layout,
            .display = &display,
            .audio = audio,
            .always_on_top = &always_on_top,
            .all_spaces = &all_spaces,
            .pin_to_desktop = &pin_to_desktop,
            .hide_from_capture = &hide_from_capture,
            .click_through = &click_through,
            .snap_to_edges = &snap_to_edges,
            .global_hotkeys = &global_hotkeys,
            .dark_mode_brightness = &dark_mode_brightness,
            .save_position = &save_position,
            .show_tray = &show_tray,
            .show_dock = &show_dock,
            .live_dock_icon = &live_dock_icon,
            .borderless = borderless,
            .native_app = false,
            .mono_accent = &mono_accent,
            .mono_color = &mono_color,
        };
        bool native_app = false;
#ifdef __APPLE__
        MarkeeMacUI mac_ui = {
            .user = &app,
            .run = run_command,
            .state = get_app_state,
            .setting_changed = apply_live_setting,
            .open_url = handle_open_url,
            .get_zoom = handle_get_zoom,
            .set_zoom = handle_set_zoom,
            .accent_changed = handle_accent_changed,
            .display = &display,
            .audio = audio,
            .window_handle = mk_win_get_native_handle(),
            .config_path = active_config_path,
            .host = host,
            .port = actual_port,
            .token = auth_token,
            .borderless = borderless,
            .show_tray = show_tray,
            .show_dock = show_dock,
            .dock_explicit = dock_explicit,
            .always_on_top = always_on_top,
            .all_spaces = all_spaces,
            .pin_to_desktop = pin_to_desktop,
            .hide_from_capture = hide_from_capture,
            .click_through = click_through,
            .global_hotkeys = global_hotkeys,
            .live_dock_icon = live_dock_icon,
        };
        macos_ui_install(&mac_ui);
        native_app = macos_ui_is_native_app();
        app.native_app = native_app;
#else
        (void)dock_explicit;
        (void)live_dock_icon;
        (void)snap_to_edges;
        (void)global_hotkeys;
        (void)dark_mode_brightness;
#endif
        if (native_app) mk_win_set_exit_key(MK_KEY_NULL);  /* Mac apps quit with Cmd-Q, not Esc */

        MarkeeTray *tray = NULL;
        if (show_tray) {
            MarkeeTrayConfig tray_cfg = {
                .appq = appq,
                .host = host,
                .port = actual_port,
                .token = auth_token,
                .config_path = active_config_path,
                .width = width,
                .height = height,
            };
            tray = tray_start(&tray_cfg);
        }

        MarkeeActivity *activity = activity_create(wake_on_draw);
        uint64_t last_activity_frames = display_get_frames_received(&display);

        bool was_dragging = false;
        unsigned win_info_frames = 0;
        while (renderer_frame_begin(&layout) && !atomic_load(&g_quit)) {
            if (!native_app && hotkey(MK_KEY_Q)) break;
            bool resize_done = false;
            bool now_dragging = false;
            if (!renderer_handle_resize(&layout, &resize_done)) {
                now_dragging = renderer_handle_drag(&layout);
            }
#ifdef __APPLE__
            if (was_dragging && !now_dragging && snap_to_edges) {
                macos_ui_snap_to_edges(layout.body_x, layout.body_y, layout.body_w, layout.body_h);
            }
#else
            (void)was_dragging; /* edge snapping is macOS-only */
#endif
            was_dragging = now_dragging;
            if (resize_done) {
                printf("zoom = %.2f\n", layout.zoom);
                fflush(stdout);
            }
            {
                int cx = -1, cy = -1;
                const char *cbtn = NULL;
                int hit = renderer_poll_click(&layout, &cx, &cy, &cbtn);
                if (hit == 1) {
                    display_push_event(&display, MARKEE_EVT_CLICK, cx, cy, cbtn);
                } else if (hit == 2) {
#ifdef __APPLE__
                    bool ctx_click = (cbtn && strcmp(cbtn, "right") == 0) ||
                                     (cbtn && strcmp(cbtn, "left") == 0 &&
                                      (renderer_key_down(MK_KEY_LEFT_CONTROL) || renderer_key_down(MK_KEY_RIGHT_CONTROL)));
                    if (ctx_click) {
                        macos_ui_show_context_menu();
                    } else
#endif
                    {
#ifdef __APPLE__
                        macos_ui_haptic_tap();
#endif
                        display_push_event(&display, MARKEE_EVT_BUTTON, -1, -1, "bezel");
                    }
                }
            }
            if (!renderer_is_layer_shell() && mk_win_has_dropped_files()) {
                MkDroppedFiles dropped = mk_win_load_dropped_files();
                for (size_t fi = 0; fi < dropped.count; fi++) {
#ifdef __APPLE__
                    if (macos_ui_open_file(dropped.paths[fi])) break;
#else
                    const char *fpath = dropped.paths[fi];
                    FILE *fp = fpath ? fopen(fpath, "rb") : NULL;
                    if (fp) {
                        if (fseek(fp, 0, SEEK_END) == 0) {
                            long sz = ftell(fp);
                            if (sz > 0 && (size_t)sz <= MARKEE_GIF_MAX_BYTES) {
                                rewind(fp);
                                uint8_t *buf = malloc((size_t)sz);
                                if (buf && fread(buf, 1, (size_t)sz, fp) == (size_t)sz) {
                                    bool loaded = false;
                                    if (gif_has_magic(buf, (size_t)sz)) {
                                        loaded = display_load_gif_ex(&display, buf, (size_t)sz, -1,
                                                                     MARKEE_GIF_FIT_CONTAIN, 1.0,
                                                                     0, 0, 0, NULL, NULL, 0) == MARKEE_OK;
                                    } else if (display_has_png_magic(buf, (size_t)sz)) {
                                        loaded = display_load_png(&display, buf, (size_t)sz, NULL, NULL) == MARKEE_OK;
                                    } else {
                                        loaded = draw_exec_json_ex(&display, (const char *)buf, (size_t)sz,
                                                                   0.0, 0.0, NULL, NULL, 0);
                                    }
                                    free(buf);
                                    fclose(fp);
                                    if (loaded) break;
                                    continue;
                                }
                                free(buf);
                            }
                        }
                        fclose(fp);
                    }
#endif
                }
                mk_win_unload_dropped_files(&dropped);
            }
            if (hotkey(MK_KEY_SPACE) || hotkey(MK_KEY_ENTER)) run_command(MARKEE_CMD_ACTION, 0, &app);
            if (hotkey(MK_KEY_ONE) || hotkey(MK_KEY_KP_1)) run_command(MARKEE_CMD_SOUND, 1, &app);
            if (hotkey(MK_KEY_TWO) || hotkey(MK_KEY_KP_2)) run_command(MARKEE_CMD_SOUND, 2, &app);
            if (hotkey(MK_KEY_THREE) || hotkey(MK_KEY_KP_3)) run_command(MARKEE_CMD_SOUND, 3, &app);
            if (hotkey(MK_KEY_C)) run_command(MARKEE_CMD_CLEAR, 0, &app);
            if (hotkey(MK_KEY_D)) run_command(MARKEE_CMD_DEMO, 0, &app);
            if (hotkey(MK_KEY_K)) run_command(MARKEE_CMD_CASE, -1, &app);
            if (hotkey(MK_KEY_M)) run_command(MARKEE_CMD_MONO, 0, &app);
            if (hotkey(MK_KEY_P)) {
                bool shift = renderer_key_down(MK_KEY_LEFT_SHIFT) || renderer_key_down(MK_KEY_RIGHT_SHIFT);
                run_command(MARKEE_CMD_SHAPE, shift ? -2 : -1, &app);
            }
            if (hotkey(MK_KEY_R)) run_command(MARKEE_CMD_RECORD, 0, &app);
            if (hotkey(MK_KEY_F12)) run_command(MARKEE_CMD_SNAPSHOT, 0, &app);
            if (hotkey(MK_KEY_T)) run_command(MARKEE_CMD_ON_TOP, 0, &app);
            if (hotkey(MK_KEY_EQUAL) || hotkey(MK_KEY_KP_ADD)) run_command(MARKEE_CMD_BRIGHTER, 0, &app);
            if (hotkey(MK_KEY_MINUS) || hotkey(MK_KEY_KP_SUBTRACT)) run_command(MARKEE_CMD_DIMMER, 0, &app);

            double now = mk_win_get_time();
            appq_drain(appq, handle_app_action, &app);
            if (tray) {
                MarkeeAppState tray_state;
                memset(&tray_state, 0, sizeof(tray_state));
                get_app_state(&tray_state, &app);
                tray_set_state(tray, &tray_state);
            }
#ifdef __APPLE__
            {
                bool rec_now = false;
                display_get_record_status(&display, &rec_now, NULL, NULL, NULL);
                macos_ui_update_status_item(rec_now);
            }
#endif
            display_tick(&display, display_clock(&display, now));
            {
                uint64_t frames = display_get_frames_received(&display);
                if (frames != last_activity_frames) {
                    last_activity_frames = frames;
                    activity_ping(activity, now);
                }
            }
            {
                int pending_snd = display_take_pending_alert(&display);
                if (pending_snd > 0) audio_trigger(audio, pending_snd, 100);
            }
            audio_tick(audio);

            uint8_t brightness = 100;
            display_snapshot(&display, frame_buf, display.frame_bytes, &brightness);
#ifdef __APPLE__
            if (dark_mode_brightness > 0 && macos_ui_is_dark_mode() && brightness > dark_mode_brightness) {
                brightness = dark_mode_brightness;
            }
            if (macos_ui_is_power_saving()) {
                mk_win_poll_events();
                struct timespec idle_ts = {.tv_sec = 0, .tv_nsec = 50000000L}; /* 20 Hz poll while occluded/locked */
                nanosleep(&idle_ts, NULL);
                continue;
            }
            {
                bool rec_now = false;
                display_get_record_status(&display, &rec_now, NULL, NULL, NULL);
                macos_ui_sync_frame(frame_buf, width, height, brightness, rec_now, now);
            }
#endif
            renderer_frame_draw(&layout, frame_buf, brightness);
            publish_window_info(&display, &layout, &win_info_frames);
        }

        if (save_position && !renderer_is_layer_shell() && (state_path[0] || markee_state_default_path(port, state_path, sizeof(state_path)))) {
            MkVec2 wp = mk_win_get_position();
            int sx = (int)wp.x + (borderless ? (int)(layout.body_x + 0.5f) : 0);
            int sy = (int)wp.y + (borderless ? (int)(layout.body_y + 0.5f) : 0);
            if (!markee_config_save_position(state_path, sx, sy)) {
                fprintf(stderr, "Warning: failed to save window position to %s\n", state_path);
            }
        }

        tray_stop(tray);
#ifdef __APPLE__
        macos_ui_shutdown();
#endif
        renderer_close_window();
        activity_destroy(activity);
        free(frame_buf);
    }

    appq_close(appq);  /* fail pending waiters before the server joins its client threads */
    mdns_advertiser_stop(mdns);
    server_stop(srv);
    programs_shutdown();
    appq_destroy(appq);
    audio_destroy(audio);
    display_destroy(&display);
    return 0;
}
