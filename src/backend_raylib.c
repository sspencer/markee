#define _POSIX_C_SOURCE 200809L

#include "platform_win.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__linux__)
#include <dlfcn.h>
#include <errno.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>
#endif

#include "raylib.h"
#include "rlgl.h"

/* ---- Linux GLFW/X11/Hyprland windowing workarounds ---- */

#if defined(__linux__)
/* ISO C11 -Wpedantic-safe dlsym loader (avoids direct void* -> fn ptr cast). */
static bool linux_load_sym(void *lib, const char *name, void *out_ptr, size_t sz) {
    void *sym = dlsym(lib, name);
    if (!sym) return false;
    memcpy(out_ptr, &sym, sz);
    return true;
}

typedef struct {
    char *res_name;
    char *res_class;
} MkXClassHint;

typedef int (*fn_x11_error_handler)(void *dpy, void *ev);
typedef void *(*fn_XOpenDisplay)(const char *name);
typedef int (*fn_XCloseDisplay)(void *dpy);
typedef int (*fn_XSetClassHint)(void *dpy, unsigned long win, MkXClassHint *hints);
typedef int (*fn_XSync)(void *dpy, int discard);
typedef fn_x11_error_handler (*fn_XSetErrorHandler)(fn_x11_error_handler handler);

static int linux_x11_ignore_error(void *dpy, void *ev) {
    (void)dpy;
    (void)ev;
    return 0;
}

/* Give X11/XWayland windows a stable WM_CLASS ("markee" / "markee-borderless")
 * instead of GLFW's default of copying the dynamic window title. */
static void linux_set_x11_wm_class(bool borderless) {
    const char *disp = getenv("DISPLAY");
    if (!disp || !*disp) return;

    void *raw = GetWindowHandle();
    if (!raw) return;

    unsigned long xid = 0;
    uintptr_t ptr_val = (uintptr_t)raw;
    if (ptr_val <= 0x1fffffffUL) {
        /* Older raylib builds returned the X11 Window XID directly as void*. */
        xid = (unsigned long)ptr_val;
    } else {
        /* raylib 5.5+/6.x returns &static_x11_window on X11. */
        memcpy(&xid, raw, sizeof(xid));
    }
    /* X11 Resource IDs are 29-bit non-zero integers; reject non-X11 handles (e.g. wl_surface*). */
    if (xid == 0 || xid > 0x1fffffffUL) return;

    void *lib = dlopen("libX11.so.6", RTLD_LAZY | RTLD_LOCAL);
    if (!lib) return;

    fn_XOpenDisplay p_open = NULL;
    fn_XCloseDisplay p_close = NULL;
    fn_XSetClassHint p_set_class = NULL;
    fn_XSync p_sync = NULL;
    fn_XSetErrorHandler p_set_err = NULL;

    if (linux_load_sym(lib, "XOpenDisplay", &p_open, sizeof(p_open)) &&
        linux_load_sym(lib, "XCloseDisplay", &p_close, sizeof(p_close)) &&
        linux_load_sym(lib, "XSetClassHint", &p_set_class, sizeof(p_set_class)) &&
        linux_load_sym(lib, "XSync", &p_sync, sizeof(p_sync)) &&
        linux_load_sym(lib, "XSetErrorHandler", &p_set_err, sizeof(p_set_err))) {
        void *dpy = p_open(NULL);
        if (dpy) {
            char res_name[] = "markee";
            char res_class_normal[] = "markee";
            char res_class_borderless[] = "markee-borderless";
            MkXClassHint hint = {
                .res_name = res_name,
                .res_class = borderless ? res_class_borderless : res_class_normal,
            };
            fn_x11_error_handler prev_err = p_set_err(linux_x11_ignore_error);
            (void)p_set_class(dpy, xid, &hint);
            (void)p_sync(dpy, 0);
            (void)p_set_err(prev_err);
            (void)p_close(dpy);
        }
    }

    (void)dlclose(lib);
}

static bool linux_hyprland_ipc_once(const char *sock_path, const char *cmd,
                                    char *resp, size_t resp_cap) {
    if (!sock_path || !*sock_path || !cmd || !*cmd) return false;

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    if (strlen(sock_path) >= sizeof(addr.sun_path)) return false;
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return false;

    struct timeval tv = {.tv_sec = 0, .tv_usec = 200000};
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return false;
    }

    size_t len = strlen(cmd);
    size_t off = 0;
    while (off < len) {
        ssize_t nw = write(fd, cmd + off, len - off);
        if (nw < 0) {
            if (errno == EINTR) continue;
            close(fd);
            return false;
        }
        off += (size_t)nw;
    }

    size_t total = 0;
    if (resp && resp_cap > 0) {
        while (total + 1 < resp_cap) {
            ssize_t nr = read(fd, resp + total, resp_cap - 1 - total);
            if (nr < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (nr == 0) break;
            total += (size_t)nr;
        }
        resp[total] = '\0';
    }
    close(fd);
    return total > 0;
}

static bool linux_hyprland_ipc(const char *cmd, char *resp, size_t resp_cap) {
    const char *sig = getenv("HYPRLAND_INSTANCE_SIGNATURE");
    if (!sig || !*sig) return false;

    char path[256];
    const char *xdg = getenv("XDG_RUNTIME_DIR");
    if (xdg && *xdg) {
        int n = snprintf(path, sizeof(path), "%s/hypr/%s/.socket.sock", xdg, sig);
        if (n > 0 && (size_t)n < sizeof(path) &&
            linux_hyprland_ipc_once(path, cmd, resp, resp_cap)) {
            return true;
        }
    }

    int n = snprintf(path, sizeof(path), "/tmp/hypr/%s/.socket.sock", sig);
    if (n > 0 && (size_t)n < sizeof(path)) {
        return linux_hyprland_ipc_once(path, cmd, resp, resp_cap);
    }
    return false;
}

static int g_hypr_borderless_retries = 0;

/* Hyprland/Omarchy titlebar plugins (e.g. hyprbars) ignore X11 _MOTIF_WM_HINTS on
 * floating XWayland windows. Ask Hyprland directly via IPC to disable decorations,
 * borders, shadows, blur, and inactive dimming for our borderless window.
 * Supports both Hyprland >= 0.57 (Lua dispatchers) and older Hyprland (/setprop). */
static bool linux_hyprland_apply_borderless(void) {
    const char *sig = getenv("HYPRLAND_INSTANCE_SIGNATURE");
    if (!sig || !*sig) return true; /* not running under Hyprland */

    long pid = (long)getpid();
    char cmd[1024];
    char resp[256];

    /* Hyprland >= 0.57 Lua dispatcher API */
    int n = snprintf(
        cmd, sizeof(cmd),
        "[[BATCH]]"
        "/dispatch hl.dsp.window.set_prop({ prop = \"decorate\", value = \"0\", window = \"pid:%ld\" });"
        "/dispatch hl.dsp.window.set_prop({ prop = \"border_size\", value = \"0\", window = \"pid:%ld\" });"
        "/dispatch hl.dsp.window.set_prop({ prop = \"no_shadow\", value = \"1\", window = \"pid:%ld\" });"
        "/dispatch hl.dsp.window.set_prop({ prop = \"no_blur\", value = \"1\", window = \"pid:%ld\" });"
        "/dispatch hl.dsp.window.set_prop({ prop = \"no_dim\", value = \"1\", window = \"pid:%ld\" })",
        pid, pid, pid, pid, pid);
    if (n > 0 && (size_t)n < sizeof(cmd) &&
        linux_hyprland_ipc(cmd, resp, sizeof(resp)) &&
        strncmp(resp, "ok", 2) == 0) {
        return true;
    }

    /* Hyprland < 0.57 legacy IPC */
    n = snprintf(cmd, sizeof(cmd),
                 "[[BATCH]]"
                 "/setprop pid:%ld decorate 0 lock;"
                 "/setprop pid:%ld border_size 0 lock;"
                 "/setprop pid:%ld no_shadow 1 lock;"
                 "/setprop pid:%ld no_blur 1 lock;"
                 "/setprop pid:%ld no_dim 1 lock",
                 pid, pid, pid, pid, pid);
    if (n > 0 && (size_t)n < sizeof(cmd) &&
        linux_hyprland_ipc(cmd, resp, sizeof(resp)) &&
        strncmp(resp, "ok", 2) == 0) {
        return true;
    }

    return false;
}
#endif

/* ---- MkCanvas implementation backed by Raylib 2D primitives ---- */

static Color to_rl_color(MkColor c) {
    return (Color){c.r, c.g, c.b, c.a};
}

static Rectangle to_rl_rect(MkRect r) {
    return (Rectangle){r.x, r.y, r.w, r.h};
}

static void rl_clear(void *ctx, MkColor color) {
    (void)ctx;
    ClearBackground(to_rl_color(color));
}

static void rl_fill_rect(void *ctx, MkRect r, MkColor color) {
    (void)ctx;
    DrawRectangleRec(to_rl_rect(r), to_rl_color(color));
}

static void rl_stroke_rect(void *ctx, MkRect r, float thick, MkColor color) {
    (void)ctx;
    DrawRectangleLinesEx(to_rl_rect(r), thick, to_rl_color(color));
}

static void rl_fill_rounded_rect(void *ctx, MkRect r, float roundness, int segments, MkColor color) {
    (void)ctx;
    DrawRectangleRounded(to_rl_rect(r), roundness, segments, to_rl_color(color));
}

static void rl_stroke_rounded_rect(void *ctx, MkRect r, float roundness, int segments, float thick, MkColor color) {
    (void)ctx;
    DrawRectangleRoundedLinesEx(to_rl_rect(r), roundness, segments, thick, to_rl_color(color));
}

static void rl_fill_gradient_h(void *ctx, int x, int y, int w, int h, MkColor left, MkColor right) {
    (void)ctx;
    DrawRectangleGradientH(x, y, w, h, to_rl_color(left), to_rl_color(right));
}

static void rl_fill_gradient_v(void *ctx, int x, int y, int w, int h, MkColor top, MkColor bottom) {
    (void)ctx;
    DrawRectangleGradientV(x, y, w, h, to_rl_color(top), to_rl_color(bottom));
}

static void rl_fill_circle(void *ctx, float cx, float cy, float radius, MkColor color) {
    (void)ctx;
    DrawCircleV((Vector2){cx, cy}, radius, to_rl_color(color));
}

static void rl_stroke_circle(void *ctx, float cx, float cy, float radius, MkColor color) {
    (void)ctx;
    DrawCircleLinesV((Vector2){cx, cy}, radius, to_rl_color(color));
}

static void rl_fill_ellipse(void *ctx, int cx, int cy, float rx, float ry, MkColor color) {
    (void)ctx;
    DrawEllipse(cx, cy, rx, ry, to_rl_color(color));
}

static void rl_draw_line(void *ctx, float x1, float y1, float x2, float y2, float thick, MkColor color) {
    (void)ctx;
    DrawLineEx((Vector2){x1, y1}, (Vector2){x2, y2}, thick, to_rl_color(color));
}

static const MkCanvas g_rl_canvas = {
    .ctx                 = NULL,
    .clear               = rl_clear,
    .fill_rect           = rl_fill_rect,
    .stroke_rect         = rl_stroke_rect,
    .fill_rounded_rect   = rl_fill_rounded_rect,
    .stroke_rounded_rect = rl_stroke_rounded_rect,
    .fill_gradient_h     = rl_fill_gradient_h,
    .fill_gradient_v     = rl_fill_gradient_v,
    .fill_circle         = rl_fill_circle,
    .stroke_circle       = rl_stroke_circle,
    .fill_ellipse        = rl_fill_ellipse,
    .draw_line           = rl_draw_line,
};

/* ---- Input mapping ---- */

static int to_rl_mouse(int button) {
    switch (button) {
        case MK_MOUSE_RIGHT: return MOUSE_BUTTON_RIGHT;
        case MK_MOUSE_LEFT:
        default:             return MOUSE_BUTTON_LEFT;
    }
}

static int to_rl_cursor(int cursor) {
    switch (cursor) {
        case MK_CURSOR_RESIZE_NWSE: return MOUSE_CURSOR_RESIZE_NWSE;
        case MK_CURSOR_RESIZE_NESW: return MOUSE_CURSOR_RESIZE_NESW;
        case MK_CURSOR_DEFAULT:
        default:                    return MOUSE_CURSOR_DEFAULT;
    }
}

static int to_rl_key(int key) {
    switch (key) {
        case MK_KEY_NULL:          return KEY_NULL;
        case MK_KEY_SPACE:         return KEY_SPACE;
        case MK_KEY_MINUS:         return KEY_MINUS;
        case MK_KEY_ZERO:          return KEY_ZERO;
        case MK_KEY_ONE:           return KEY_ONE;
        case MK_KEY_TWO:           return KEY_TWO;
        case MK_KEY_THREE:         return KEY_THREE;
        case MK_KEY_EQUAL:         return KEY_EQUAL;
        case MK_KEY_C:             return KEY_C;
        case MK_KEY_D:             return KEY_D;
        case MK_KEY_K:             return KEY_K;
        case MK_KEY_M:             return KEY_M;
        case MK_KEY_P:             return KEY_P;
        case MK_KEY_Q:             return KEY_Q;
        case MK_KEY_R:             return KEY_R;
        case MK_KEY_T:             return KEY_T;
        case MK_KEY_ESCAPE:        return KEY_ESCAPE;
        case MK_KEY_ENTER:         return KEY_ENTER;
        case MK_KEY_F1:            return KEY_F1;
        case MK_KEY_F11:           return KEY_F11;
        case MK_KEY_F12:           return KEY_F12;
        case MK_KEY_KP_1:          return KEY_KP_1;
        case MK_KEY_KP_2:          return KEY_KP_2;
        case MK_KEY_KP_3:          return KEY_KP_3;
        case MK_KEY_KP_SUBTRACT:   return KEY_KP_SUBTRACT;
        case MK_KEY_KP_ADD:        return KEY_KP_ADD;
        case MK_KEY_KP_ENTER:      return KEY_KP_ENTER;
        case MK_KEY_LEFT_SHIFT:    return KEY_LEFT_SHIFT;
        case MK_KEY_LEFT_CONTROL:  return KEY_LEFT_CONTROL;
        case MK_KEY_LEFT_ALT:      return KEY_LEFT_ALT;
        case MK_KEY_LEFT_SUPER:    return KEY_LEFT_SUPER;
        case MK_KEY_RIGHT_SHIFT:   return KEY_RIGHT_SHIFT;
        case MK_KEY_RIGHT_CONTROL: return KEY_RIGHT_CONTROL;
        case MK_KEY_RIGHT_ALT:     return KEY_RIGHT_ALT;
        case MK_KEY_RIGHT_SUPER:   return KEY_RIGHT_SUPER;
        default:                   return key;
    }
}

/* ---- Platform window lifecycle & control ---- */

void mk_win_init(int width, int height, const char *title, unsigned int flags, int target_fps) {
    SetTraceLogLevel(LOG_WARNING);

    unsigned int rl_flags = 0;
    if (flags & MK_WIN_FLAG_HIGHDPI)    rl_flags |= FLAG_WINDOW_HIGHDPI;
    if (flags & MK_WIN_FLAG_MSAA_4X)    rl_flags |= FLAG_MSAA_4X_HINT;
    if (flags & MK_WIN_FLAG_TOPMOST)    rl_flags |= FLAG_WINDOW_TOPMOST;
    if (flags & MK_WIN_FLAG_BORDERLESS) rl_flags |= FLAG_WINDOW_UNDECORATED | FLAG_WINDOW_TRANSPARENT;
    if (flags & MK_WIN_FLAG_HIDDEN)     rl_flags |= FLAG_WINDOW_HIDDEN;
    SetConfigFlags(rl_flags);

#if defined(__linux__)
    if ((flags & MK_WIN_FLAG_HIDDEN) == 0) {
        /* GLFW's X11 backend only finds the diagonal resize cursors through an Xcursor theme, and it looks one
         * up only when XCURSOR_THEME (or the Xcursor.theme resource) names it. Hyprland/XWayland sessions
         * often leave it unset, so SetMouseCursor(MOUSE_CURSOR_RESIZE_NWSE/NESW) fails with GLFW error 65547
         * "Standard cursor shape unavailable". Fall back to the system "default" theme. */
        const char *xcursor_theme = getenv("XCURSOR_THEME");
        if (!xcursor_theme || !*xcursor_theme) {
            setenv("XCURSOR_THEME", "default", 1);
        }
    }
#endif

    InitWindow(width, height, title ? title : "markee");

#if defined(__linux__)
    if ((flags & MK_WIN_FLAG_HIDDEN) == 0) {
        bool borderless = (flags & MK_WIN_FLAG_BORDERLESS) != 0;
        linux_set_x11_wm_class(borderless);
        if (borderless) {
            if (!linux_hyprland_apply_borderless()) {
                /* XWayland may finish mapping the window a few frames after InitWindow(). */
                g_hypr_borderless_retries = 60;
            } else {
                g_hypr_borderless_retries = 0;
            }
        } else {
            g_hypr_borderless_retries = 0;
        }
    } else {
        g_hypr_borderless_retries = 0;
    }
#endif

    if (target_fps > 0) {
        SetTargetFPS(target_fps);
    }
}

void mk_win_close(void) {
    CloseWindow();
}

bool mk_win_should_close(void) {
    return WindowShouldClose();
}

void mk_win_poll_events(void) {
    PollInputEvents();
}

void mk_win_set_size(int width, int height) {
    SetWindowSize(width, height);
}

void mk_win_set_position(int x, int y) {
    SetWindowPosition(x, y);
}

MkVec2 mk_win_get_position(void) {
    Vector2 p = GetWindowPosition();
    return (MkVec2){p.x, p.y};
}

void mk_win_get_monitor_info(int *out_w, int *out_h, int *out_phys_w_mm) {
    int monitor = GetCurrentMonitor();
    if (out_w) *out_w = GetMonitorWidth(monitor);
    if (out_h) *out_h = GetMonitorHeight(monitor);
    if (out_phys_w_mm) *out_phys_w_mm = GetMonitorPhysicalWidth(monitor);
}

void mk_win_set_topmost(bool enabled) {
    if (enabled) {
        SetWindowState(FLAG_WINDOW_TOPMOST);
    } else {
        ClearWindowState(FLAG_WINDOW_TOPMOST);
    }
}

void mk_win_set_focused(void) {
    if (IsWindowMinimized()) RestoreWindow();
    SetWindowFocused();
}

void mk_win_set_exit_key(int key) {
    SetExitKey(to_rl_key(key));
}

void *mk_win_get_native_handle(void) {
    return GetWindowHandle();
}

uint32_t mk_win_get_window_id(void) {
    return 0;
}

MkVec2 mk_win_mouse_pos(void) {
    Vector2 p = GetMousePosition();
    return (MkVec2){p.x, p.y};
}

bool mk_win_mouse_pressed(int button) {
    return IsMouseButtonPressed(to_rl_mouse(button));
}

bool mk_win_mouse_down(int button) {
    return IsMouseButtonDown(to_rl_mouse(button));
}

bool mk_win_mouse_released(int button) {
    return IsMouseButtonReleased(to_rl_mouse(button));
}

void mk_win_set_cursor(int cursor) {
    SetMouseCursor(to_rl_cursor(cursor));
}

bool mk_win_key_pressed(int key) {
    return IsKeyPressed(to_rl_key(key));
}

bool mk_win_key_down(int key) {
    return IsKeyDown(to_rl_key(key));
}

bool mk_win_has_dropped_files(void) {
    return IsFileDropped();
}

MkDroppedFiles mk_win_load_dropped_files(void) {
    MkDroppedFiles out = {0};
    FilePathList *list = malloc(sizeof(*list));
    if (!list) return out;
    *list = LoadDroppedFiles();
    out.paths = list->paths;
    out.count = list->count;
    out.internal = list;
    return out;
}

void mk_win_unload_dropped_files(MkDroppedFiles *files) {
    if (!files || !files->internal) return;
    FilePathList *list = (FilePathList *)files->internal;
    UnloadDroppedFiles(*list);
    free(list);
    files->paths = NULL;
    files->count = 0;
    files->internal = NULL;
}

double mk_win_get_time(void) {
    return GetTime();
}

float mk_win_get_frame_time(void) {
    return GetFrameTime();
}

void mk_win_begin_frame(void) {
#if defined(__linux__)
    if (g_hypr_borderless_retries > 0) {
        if (linux_hyprland_apply_borderless()) {
            g_hypr_borderless_retries = 0;
        } else {
            g_hypr_borderless_retries--;
        }
    }
#endif
    BeginDrawing();
}

void mk_win_end_frame(void) {
    EndDrawing();
}

const MkCanvas *mk_win_canvas(void) {
    return &g_rl_canvas;
}

bool mk_win_retains_frame(void) {
    return false;
}

bool mk_win_take_surface_dirty(void) {
    return true;
}

/* ---- Offscreen RGBA8 target for Wayland --layer-shell ---- */

struct MkOffscreenTarget {
    RenderTexture2D rt;
};

MkOffscreenTarget *mk_win_offscreen_create(int width, int height) {
    if (width <= 0 || height <= 0) return NULL;
    MkOffscreenTarget *target = calloc(1, sizeof(*target));
    if (!target) return NULL;
    target->rt = LoadRenderTexture(width, height);
    if (target->rt.id == 0) {
        free(target);
        return NULL;
    }
    return target;
}

void mk_win_offscreen_destroy(MkOffscreenTarget *rt) {
    if (!rt) return;
    if (rt->rt.id != 0) {
        UnloadRenderTexture(rt->rt);
    }
    free(rt);
}

const MkCanvas *mk_win_offscreen_begin(MkOffscreenTarget *rt) {
    if (!rt || rt->rt.id == 0) return NULL;
    BeginTextureMode(rt->rt);
    /* Keep the target premultiplied: color = src*a + dst*(1-a), alpha = a + dst_a*(1-a). */
    rlSetBlendFactorsSeparate(RL_SRC_ALPHA, RL_ONE_MINUS_SRC_ALPHA, RL_ONE, RL_ONE_MINUS_SRC_ALPHA,
                              RL_FUNC_ADD, RL_FUNC_ADD);
    BeginBlendMode(BLEND_CUSTOM_SEPARATE);
    return &g_rl_canvas;
}

uint8_t *mk_win_offscreen_end_readback(MkOffscreenTarget *rt, int *out_w, int *out_h, bool *out_bottom_up) {
    if (out_w) *out_w = 0;
    if (out_h) *out_h = 0;
    if (out_bottom_up) *out_bottom_up = true;
    if (!rt || rt->rt.id == 0) return NULL;

    EndBlendMode();
    EndTextureMode();

    int w = rt->rt.texture.width;
    int h = rt->rt.texture.height;
    unsigned char *px = rlReadTexturePixels(rt->rt.texture.id, w, h, rt->rt.texture.format);
    if (!px) return NULL;
    if (out_w) *out_w = w;
    if (out_h) *out_h = h;
    if (out_bottom_up) *out_bottom_up = true;
    return (uint8_t *)px;
}

void mk_win_offscreen_free_pixels(uint8_t *pixels) {
    if (pixels) {
        MemFree(pixels);
    }
}
