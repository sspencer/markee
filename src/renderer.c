#define _POSIX_C_SOURCE 200809L

#include "renderer.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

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
#include "wlayer.h"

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

static bool g_system_dark_mode = false;

void renderer_set_system_dark_mode(bool dark) {
    g_system_dark_mode = dark;
}

bool renderer_parse_case_theme(const char *s, MarkeeCaseTheme *out_theme) {
    if (!s || !*s || !out_theme) return false;
    if (strcasecmp(s, "white") == 0 || strcasecmp(s, "default") == 0) {
        *out_theme = MARKEE_CASE_WHITE;
        return true;
    }
    if (strcasecmp(s, "charcoal") == 0 || strcasecmp(s, "black") == 0 || strcasecmp(s, "dark") == 0) {
        *out_theme = MARKEE_CASE_CHARCOAL;
        return true;
    }
    if (strcasecmp(s, "orange") == 0) {
        *out_theme = MARKEE_CASE_ORANGE;
        return true;
    }
    if (strcasecmp(s, "retro") == 0 || strcasecmp(s, "beige") == 0) {
        *out_theme = MARKEE_CASE_RETRO;
        return true;
    }
    if (strcasecmp(s, "auto") == 0 || strcasecmp(s, "system") == 0) {
        *out_theme = MARKEE_CASE_AUTO;
        return true;
    }
    return false;
}

const char *renderer_case_theme_name(MarkeeCaseTheme theme) {
    switch (theme) {
        case MARKEE_CASE_CHARCOAL: return "charcoal";
        case MARKEE_CASE_ORANGE:   return "orange";
        case MARKEE_CASE_RETRO:    return "retro";
        case MARKEE_CASE_AUTO:     return "auto";
        case MARKEE_CASE_WHITE:
        default:                   return "white";
    }
}

static const char *const PIXEL_SHAPE_NAMES[MARKEE_PIXEL_COUNT] = {
    [MARKEE_PIXEL_SQUARE] = "square",
    [MARKEE_PIXEL_CIRCLE] = "circle",
    [MARKEE_PIXEL_SMD] = "smd",
    [MARKEE_PIXEL_BULB] = "bulb",
    [MARKEE_PIXEL_LCD] = "lcd",
    [MARKEE_PIXEL_VFD] = "vfd",
    [MARKEE_PIXEL_INCANDESCENT] = "incandescent",
    [MARKEE_PIXEL_PLASMA] = "plasma",
    [MARKEE_PIXEL_CRT] = "crt",
    [MARKEE_PIXEL_FLIPDOT] = "flipdot",
};

bool renderer_parse_pixel_shape(const char *s, MarkeePixelShape *out_shape) {
    if (!s || !out_shape) return false;
    for (int i = 0; i < MARKEE_PIXEL_COUNT; i++) {
        if (strcasecmp(s, PIXEL_SHAPE_NAMES[i]) == 0) {
            *out_shape = (MarkeePixelShape)i;
            return true;
        }
    }
    return false;
}

const char *renderer_pixel_shape_name(MarkeePixelShape shape) {
    return (shape >= 0 && shape < MARKEE_PIXEL_COUNT) ? PIXEL_SHAPE_NAMES[shape] : "square";
}

bool renderer_parse_corner(const char *s, MarkeeWindowCorner *out_corner) {
    if (!s || !*s || !out_corner) return false;
    if (strcasecmp(s, "center") == 0 || strcasecmp(s, "middle") == 0 || strcasecmp(s, "c") == 0) {
        *out_corner = MARKEE_CORNER_CENTER;
        return true;
    }
    if (strcasecmp(s, "nw") == 0 || strcasecmp(s, "northwest") == 0 ||
        strcasecmp(s, "top-left") == 0 || strcasecmp(s, "topleft") == 0 || strcasecmp(s, "tl") == 0) {
        *out_corner = MARKEE_CORNER_TOP_LEFT;
        return true;
    }
    if (strcasecmp(s, "ne") == 0 || strcasecmp(s, "northeast") == 0 ||
        strcasecmp(s, "top-right") == 0 || strcasecmp(s, "topright") == 0 || strcasecmp(s, "tr") == 0) {
        *out_corner = MARKEE_CORNER_TOP_RIGHT;
        return true;
    }
    if (strcasecmp(s, "sw") == 0 || strcasecmp(s, "southwest") == 0 ||
        strcasecmp(s, "bottom-left") == 0 || strcasecmp(s, "bottomleft") == 0 || strcasecmp(s, "bl") == 0) {
        *out_corner = MARKEE_CORNER_BOTTOM_LEFT;
        return true;
    }
    if (strcasecmp(s, "se") == 0 || strcasecmp(s, "southeast") == 0 ||
        strcasecmp(s, "bottom-right") == 0 || strcasecmp(s, "bottomright") == 0 || strcasecmp(s, "br") == 0) {
        *out_corner = MARKEE_CORNER_BOTTOM_RIGHT;
        return true;
    }
    if (strcasecmp(s, "n") == 0 || strcasecmp(s, "north") == 0 ||
        strcasecmp(s, "top") == 0 || strcasecmp(s, "top-center") == 0 || strcasecmp(s, "tc") == 0) {
        *out_corner = MARKEE_CORNER_TOP;
        return true;
    }
    if (strcasecmp(s, "s") == 0 || strcasecmp(s, "south") == 0 ||
        strcasecmp(s, "bottom") == 0 || strcasecmp(s, "bottom-center") == 0 || strcasecmp(s, "bc") == 0) {
        *out_corner = MARKEE_CORNER_BOTTOM;
        return true;
    }
    if (strcasecmp(s, "w") == 0 || strcasecmp(s, "west") == 0 ||
        strcasecmp(s, "left") == 0 || strcasecmp(s, "middle-left") == 0 ||
        strcasecmp(s, "center-left") == 0 || strcasecmp(s, "ml") == 0 || strcasecmp(s, "cl") == 0) {
        *out_corner = MARKEE_CORNER_LEFT;
        return true;
    }
    if (strcasecmp(s, "e") == 0 || strcasecmp(s, "east") == 0 ||
        strcasecmp(s, "right") == 0 || strcasecmp(s, "middle-right") == 0 ||
        strcasecmp(s, "center-right") == 0 || strcasecmp(s, "mr") == 0 || strcasecmp(s, "cr") == 0) {
        *out_corner = MARKEE_CORNER_RIGHT;
        return true;
    }
    return false;
}

static bool parse_axis_coord(const char *s, size_t len,
                             bool *out_centered, bool *out_from_end, int *out_val) {
    if (!s || len == 0 || len >= 32) return false;
    char buf[32];
    memcpy(buf, s, len);
    buf[len] = '\0';
    if (strcasecmp(buf, "center") == 0 || strcasecmp(buf, "middle") == 0 || strcasecmp(buf, "c") == 0) {
        *out_centered = true;
        *out_from_end = false;
        *out_val = 0;
        return true;
    }
    char *end = NULL;
    long v = strtol(buf, &end, 10);
    if (end == buf || *end != '\0' || v < -16384 || v > 16384) return false;
    *out_centered = false;
    *out_from_end = (buf[0] == '-');
    *out_val = (int)v;
    return true;
}

bool renderer_parse_position(const char *s, MarkeeWindowOpts *out_opts) {
    if (!s || !*s || !out_opts) return false;

    MarkeeWindowCorner corner;
    if (renderer_parse_corner(s, &corner)) {
        out_opts->has_position = false;
        out_opts->center_x = false;
        out_opts->center_y = false;
        out_opts->from_right = false;
        out_opts->from_bottom = false;
        out_opts->corner = corner;
        return true;
    }

    const char *comma = strchr(s, ',');
    if (!comma || strchr(comma + 1, ',') != NULL) return false;

    bool cx = false, cy = false;
    bool fx = false, fy = false;
    int px = 0, py = 0;
    if (!parse_axis_coord(s, (size_t)(comma - s), &cx, &fx, &px)) return false;
    if (!parse_axis_coord(comma + 1, strlen(comma + 1), &cy, &fy, &py)) return false;

    if (cx && cy) {
        out_opts->has_position = false;
        out_opts->center_x = false;
        out_opts->center_y = false;
        out_opts->from_right = false;
        out_opts->from_bottom = false;
        out_opts->corner = MARKEE_CORNER_CENTER;
        return true;
    }

    out_opts->has_position = true;
    out_opts->center_x = cx;
    out_opts->center_y = cy;
    out_opts->from_right = fx;
    out_opts->from_bottom = fy;
    out_opts->pos_x = px;
    out_opts->pos_y = py;
    return true;
}

void renderer_compute_window_position(int mon_w, int mon_h, int win_w, int win_h,
                                      const MarkeeWindowOpts *opts,
                                      int *out_x, int *out_y) {
    int x = 0, y = 0;
    int cx = (mon_w > win_w) ? (mon_w - win_w) / 2 : 0;
    int cy = (mon_h > win_h) ? (mon_h - win_h) / 2 : 0;

    if (opts && opts->has_position) {
        if (opts->center_x) {
            x = cx;
        } else if ((opts->from_right || opts->pos_x < 0) && mon_w > 0) {
            x = mon_w - win_w + opts->pos_x;
        } else {
            x = opts->pos_x;
        }

        if (opts->center_y) {
            y = cy;
        } else if ((opts->from_bottom || opts->pos_y < 0) && mon_h > 0) {
            y = mon_h - win_h + opts->pos_y;
        } else {
            y = opts->pos_y;
        }
    } else if (mon_w > 0 && mon_h > 0) {
        const int pad_x = 24;
        const int pad_top = 48;    /* clearance for OS menu bar */
        const int pad_bottom = 64; /* clearance for dock / taskbar */
        int rx = mon_w > win_w + pad_x ? mon_w - win_w - pad_x : 0;
        int by = mon_h > win_h + pad_bottom ? mon_h - win_h - pad_bottom : 0;
        int ty = mon_h > win_h + pad_top ? pad_top : 0;
        int lx = mon_w > win_w + pad_x ? pad_x : 0;

        MarkeeWindowCorner corner = opts ? opts->corner : MARKEE_CORNER_CENTER;
        switch (corner) {
            case MARKEE_CORNER_TOP_LEFT:     x = lx; y = ty; break;
            case MARKEE_CORNER_TOP_RIGHT:    x = rx; y = ty; break;
            case MARKEE_CORNER_BOTTOM_LEFT:  x = lx; y = by; break;
            case MARKEE_CORNER_BOTTOM_RIGHT: x = rx; y = by; break;
            case MARKEE_CORNER_TOP:          x = cx; y = ty; break;
            case MARKEE_CORNER_BOTTOM:       x = cx; y = by; break;
            case MARKEE_CORNER_LEFT:         x = lx; y = cy; break;
            case MARKEE_CORNER_RIGHT:        x = rx; y = cy; break;
            case MARKEE_CORNER_CENTER:
            default:                         x = cx; y = cy; break;
        }
    }
    if (out_x) *out_x = x;
    if (out_y) *out_y = y;
}

MarkeeLayout renderer_compute_layout(int width, int height, float zoom,
                                     MarkeePixelShape pixel_shape,
                                     float override_dpi,
                                     int monitor_w, int monitor_phys_w_mm) {
    MarkeeLayout L = {0};

    if (width < MARKEE_MIN_DIM) width = MARKEE_DEFAULT_WIDTH;
    if (height < MARKEE_MIN_DIM) height = MARKEE_DEFAULT_HEIGHT;
    if (zoom <= 0.0f) zoom = MARKEE_DEFAULT_ZOOM;

    float dpi = MARKEE_DEFAULT_DPI;
    if (override_dpi > 0.0f) {
        dpi = override_dpi;
    } else if (monitor_w > 0 && monitor_phys_w_mm > 0) {
        float detected = (float)monitor_w / ((float)monitor_phys_w_mm / MARKEE_MM_PER_INCH);
        if (detected >= MARKEE_MIN_VALID_DPI && detected <= MARKEE_MAX_VALID_DPI) {
            dpi = detected;
        }
    }

    L.width = width;
    L.height = height;
    L.zoom = zoom;
    L.pixel_shape = pixel_shape;
    L.dpi = dpi;

    /* Effective logical DPI scaled by zoom.
     * At default 72x16 and zoom=1.0, this reproduces the exact 6.35-inch LED matrix
     * and plastic enclosure geometry. */
    float eff_dpi = dpi * zoom;
    float ref_matrix_w = MARKEE_MATRIX_WIDTH_INCHES * eff_dpi;

    L.cell_pitch = ref_matrix_w / (float)MARKEE_DEFAULT_WIDTH;
    L.matrix_w = L.cell_pitch * (float)width;
    L.matrix_h = L.cell_pitch * (float)height;

    /* Bezel padding around the LED matrix, sized from the reference body width
     * (168.6 mm around a 158.4 mm matrix) and kept constant in physical units so any custom
     * resolution keeps the same frame thickness. The same padding is used vertically so the
     * gap between the LEDs and the frame is even on all four sides. */
    float ref_matrix_h = L.cell_pitch * (float)MARKEE_DEFAULT_HEIGHT;
    float bezel_w_total = ref_matrix_w * (MARKEE_REF_BODY_W_MM / MARKEE_REF_MATRIX_W_MM - 1.0f) + eff_dpi * 0.18f;
    float bezel_h_total = bezel_w_total;

    L.ref_body_h = ref_matrix_h + bezel_h_total;
    L.body_w = L.matrix_w + bezel_w_total;
    L.body_h = L.matrix_h + bezel_h_total;

    /* Dark desk margin around the plastic enclosure for drop shadow & rounded silhouette */
    float margin_x = roundf(eff_dpi * 0.24f);
    float margin_y = roundf(eff_dpi * 0.24f);

    L.window_w = (int)roundf(L.body_w + margin_x * 2.0f);
    L.window_h = (int)roundf(L.body_h + margin_y * 2.0f);

    L.body_x = ((float)L.window_w - L.body_w) * 0.5f;
    L.body_y = ((float)L.window_h - L.body_h) * 0.5f;

    /* Inset black polycarbonate faceplate inside the molded plastic outer housing */
    float shell_side = roundf(eff_dpi * 0.095f);
    float shell_vert = roundf(eff_dpi * 0.095f);
    L.face_x = L.body_x + shell_side;
    L.face_y = L.body_y + shell_vert;
    L.face_w = L.body_w - shell_side * 2.0f;
    L.face_h = L.body_h - shell_vert * 2.0f;

    /* Center the LED matrix inside the black front panel */
    L.matrix_x = L.face_x + (L.face_w - L.matrix_w) * 0.5f;
    L.matrix_y = L.face_y + (L.face_h - L.matrix_h) * 0.5f;

    return L;
}

void renderer_apply_borderless_margins(MarkeeLayout *L) {
    if (!L || !L->borderless) return;
    /* In borderless mode the backdrop is fully transparent and the drop shadow extends
     * only sideways (~6.3*z) and downward (~19.1*z), never above body_y. Keeping only a
     * 1 px anti-aliasing margin on top eliminates the phantom gap below the macOS menu bar. */
    float margin_x = ceilf(7.0f * L->zoom);
    float margin_top = 1.0f;
    float margin_bottom = ceilf(20.0f * L->zoom);
    float dx = margin_x - L->body_x;
    float dy = margin_top - L->body_y;

    L->window_w = (int)roundf(L->body_w + margin_x * 2.0f);
    L->window_h = (int)roundf(L->body_h + margin_top + margin_bottom);
    L->body_x += dx;
    L->body_y += dy;
    L->face_x += dx;
    L->face_y += dy;
    L->matrix_x += dx;
    L->matrix_y += dy;
}


/* ---- Wayland layer-shell mode (--layer-shell) ---- */

static MarkeeWLayer *g_layer = NULL;
static RenderTexture2D g_layer_rt;
static int g_layer_scale = 1;
static float g_layer_dpi = 0.0f;
static MarkeeLayerShell g_layer_kind = MARKEE_LAYER_OFF;

bool renderer_parse_layer_shell(const char *s, MarkeeLayerShell *out) {
    if (!s || !out) return false;
    static const struct { const char *name; MarkeeLayerShell v; } T[] = {
        {"off", MARKEE_LAYER_OFF}, {"none", MARKEE_LAYER_OFF}, {"false", MARKEE_LAYER_OFF},
        {"no", MARKEE_LAYER_OFF}, {"0", MARKEE_LAYER_OFF},
        {"on", MARKEE_LAYER_BOTTOM}, {"true", MARKEE_LAYER_BOTTOM}, {"yes", MARKEE_LAYER_BOTTOM},
        {"1", MARKEE_LAYER_BOTTOM}, {"background", MARKEE_LAYER_BACKGROUND}, {"bottom", MARKEE_LAYER_BOTTOM},
        {"top", MARKEE_LAYER_TOP}, {"overlay", MARKEE_LAYER_OVERLAY}};
    for (size_t i = 0; i < sizeof(T) / sizeof(T[0]); i++) {
        if (strcasecmp(s, T[i].name) == 0) {
            *out = T[i].v;
            return true;
        }
    }
    return false;
}

const char *renderer_layer_shell_name(MarkeeLayerShell layer) {
    switch (layer) {
        case MARKEE_LAYER_BACKGROUND: return "background";
        case MARKEE_LAYER_BOTTOM: return "bottom";
        case MARKEE_LAYER_TOP: return "top";
        case MARKEE_LAYER_OVERLAY: return "overlay";
        case MARKEE_LAYER_OFF: break;
    }
    return "off";
}

bool renderer_is_layer_shell(void) {
    return g_layer != NULL;
}

/* Layer surfaces are drawn in buffer pixels (logical size x scale): scale the whole layout. */
static MarkeeLayout layer_layout(int width, int height, float logical_zoom, MarkeePixelShape shape,
                                 MarkeeCaseTheme case_theme, int scale, int *out_lw, int *out_lh) {
    MarkeeLayout L = renderer_compute_layout(width, height, logical_zoom * (float)scale, shape, g_layer_dpi, 0, 0);
    L.borderless = true;
    L.case_theme = case_theme;
    renderer_apply_borderless_margins(&L);
    *out_lw = (L.window_w + scale - 1) / scale;
    *out_lh = (L.window_h + scale - 1) / scale;
    return L;
}

static void layer_input_rect(const MarkeeLayout *L, int scale) {
    wlayer_set_input_rect(g_layer, (int)floorf(L->body_x / (float)scale), (int)floorf(L->body_y / (float)scale),
                          (int)ceilf(L->body_w / (float)scale), (int)ceilf(L->body_h / (float)scale));
}

static void layer_place(const MarkeeWindowOpts *opts, const MarkeeLayout *L, int scale, int lw, int lh,
                        uint32_t *out_anchor, int margin[4]) {
    const int pad = 24;
    float s = (float)scale;
    int in_left = (int)floorf(L->body_x / s);
    int in_top = (int)floorf(L->body_y / s);
    int in_right = lw - (int)ceilf((L->body_x + L->body_w) / s);
    int in_bottom = lh - (int)ceilf((L->body_y + L->body_h) / s);
    uint32_t anchor = 0;
    int h_off = pad, v_off = pad;  /* distance of the visible case from the anchored edge */
    int h = 0, v = 0;              /* -1 left/top, 0 centered, +1 right/bottom */

    if (opts->has_position) {
        if (!opts->center_x) {
            h = (opts->from_right || opts->pos_x < 0) ? 1 : -1;
            h_off = h > 0 ? -opts->pos_x : opts->pos_x;
        }
        if (!opts->center_y) {
            v = (opts->from_bottom || opts->pos_y < 0) ? 1 : -1;
            v_off = v > 0 ? -opts->pos_y : opts->pos_y;
        }
    } else {
        switch (opts->corner) {
            case MARKEE_CORNER_TOP_LEFT: h = -1; v = -1; break;
            case MARKEE_CORNER_TOP_RIGHT: h = 1; v = -1; break;
            case MARKEE_CORNER_BOTTOM_LEFT: h = -1; v = 1; break;
            case MARKEE_CORNER_BOTTOM_RIGHT: h = 1; v = 1; break;
            case MARKEE_CORNER_TOP: v = -1; break;
            case MARKEE_CORNER_BOTTOM: v = 1; break;
            case MARKEE_CORNER_LEFT: h = -1; break;
            case MARKEE_CORNER_RIGHT: h = 1; break;
            case MARKEE_CORNER_CENTER: default: break;
        }
    }
    memset(margin, 0, 4 * sizeof(int));  /* top, right, bottom, left */
    if (h < 0) { anchor |= WLAYER_ANCHOR_LEFT; margin[3] = h_off - in_left; }
    if (h > 0) { anchor |= WLAYER_ANCHOR_RIGHT; margin[1] = h_off - in_right; }
    if (v < 0) { anchor |= WLAYER_ANCHOR_TOP; margin[0] = v_off - in_top; }
    if (v > 0) { anchor |= WLAYER_ANCHOR_BOTTOM; margin[2] = v_off - in_bottom; }
    *out_anchor = anchor;
}

static int layer_protocol_value(MarkeeLayerShell k) {
    switch (k) {
        case MARKEE_LAYER_BACKGROUND: return WLAYER_BACKGROUND;
        case MARKEE_LAYER_TOP: return WLAYER_TOP;
        case MARKEE_LAYER_OVERLAY: return WLAYER_OVERLAY;
        default: return WLAYER_BOTTOM;
    }
}

static void layer_load_target(int lw, int lh) {
    if (g_layer_rt.id) UnloadRenderTexture(g_layer_rt);
    g_layer_rt = LoadRenderTexture(lw * g_layer_scale, lh * g_layer_scale);
}

/* Try to open the GUI on a layer surface. False (after a warning) to fall back to a window. */
static bool layer_init(int width, int height, float zoom, MarkeePixelShape shape, float override_dpi,
                       const MarkeeWindowOpts *opts, const char *title, MarkeeLayout *out) {
    char err[256];
    MarkeeWLayer *wl = wlayer_connect(err, sizeof(err));
    if (!wl) {
        fprintf(stderr, "Warning: --layer-shell unavailable (%s); opening a normal window.\n", err);
        return false;
    }
    WLayerOutputInfo oi = wlayer_output_info(wl);
    MarkeeLayout logical = renderer_compute_layout(width, height, zoom, shape, override_dpi, oi.logical_w,
                                                   oi.physical_w_mm);
    g_layer_dpi = logical.dpi;
    g_layer = wl;
    g_layer_scale = wlayer_scale(wl);
    int lw = 0, lh = 0;
    MarkeeLayout L = layer_layout(width, height, logical.zoom, shape, opts->case_theme, g_layer_scale, &lw, &lh);

    uint32_t anchor = 0;
    int margin[4];
    layer_place(opts, &L, g_layer_scale, lw, lh, &anchor, margin);
    g_layer_kind = opts->layer_shell;
    MarkeeLayerShell kind = g_layer_kind;
    if (opts->always_on_top && kind < MARKEE_LAYER_TOP) kind = MARKEE_LAYER_TOP;
    if (!wlayer_create_surface(wl, layer_protocol_value(kind), lw, lh, anchor, margin, err, sizeof(err))) {
        fprintf(stderr, "Warning: --layer-shell failed (%s); opening a normal window.\n", err);
        wlayer_destroy(wl);
        g_layer = NULL;
        return false;
    }
    layer_input_rect(&L, g_layer_scale);

    /* raylib still needs a GL context: a hidden window, never mapped. */
    SetConfigFlags(FLAG_WINDOW_HIDDEN);
    InitWindow(64, 64, title);
    SetTargetFPS(MARKEE_REFRESH_HZ);

    /* The scale may have been settled by the surface's first configure/enter events. */
    wlayer_dispatch(wl);
    if (wlayer_scale(wl) != g_layer_scale) {
        g_layer_scale = wlayer_scale(wl);
        L = layer_layout(width, height, logical.zoom, shape, opts->case_theme, g_layer_scale, &lw, &lh);
        wlayer_set_size(wl, lw, lh);
        layer_input_rect(&L, g_layer_scale);
    }
    layer_load_target(lw, lh);

    printf("Display calibrated: %dx%d LEDs, zoom=%.2fx, pixels=%s, case=%s, Wayland layer surface "
           "(%s layer, %dx%d at scale %d, output %dx%d, %d mm), logical DPI=%.1f, refresh=%d Hz\n",
           width, height, logical.zoom, renderer_pixel_shape_name(shape), renderer_case_theme_name(opts->case_theme),
           renderer_layer_shell_name(kind), lw, lh, g_layer_scale, oi.logical_w, oi.logical_h, oi.physical_w_mm,
           g_layer_dpi, MARKEE_REFRESH_HZ);
    fflush(stdout);
    *out = L;
    return true;
}

bool renderer_frame_begin(MarkeeLayout *L) {
    if (!g_layer) return !WindowShouldClose();
    if (!wlayer_dispatch(g_layer)) return false;
    if (wlayer_key_pressed(g_layer, KEY_ESCAPE)) return false;  /* raylib's exit key, as in a window */
    int s = wlayer_scale(g_layer);
    if (s != g_layer_scale && L) {
        float logical_zoom = L->zoom / (float)g_layer_scale;
        g_layer_scale = s;
        int lw = 0, lh = 0;
        *L = layer_layout(L->width, L->height, logical_zoom, L->pixel_shape, L->case_theme, s, &lw, &lh);
        wlayer_set_size(g_layer, lw, lh);
        layer_input_rect(L, s);
        layer_load_target(lw, lh);
    }
    return true;
}

void renderer_frame_draw(const MarkeeLayout *L, const uint8_t *pixels, uint8_t brightness) {
    BeginDrawing();
    if (g_layer && g_layer_rt.id) {
        BeginTextureMode(g_layer_rt);
        /* Keep the target premultiplied: color = src*a + dst*(1-a), alpha = a + dst_a*(1-a). */
        rlSetBlendFactorsSeparate(RL_SRC_ALPHA, RL_ONE_MINUS_SRC_ALPHA, RL_ONE, RL_ONE_MINUS_SRC_ALPHA,
                                  RL_FUNC_ADD, RL_FUNC_ADD);
        BeginBlendMode(BLEND_CUSTOM_SEPARATE);
        renderer_draw(L, pixels, brightness);
        EndBlendMode();
        EndTextureMode();
        int w = g_layer_rt.texture.width, h = g_layer_rt.texture.height;
        unsigned char *px = rlReadTexturePixels(g_layer_rt.texture.id, w, h, g_layer_rt.texture.format);
        if (px) {
            wlayer_present(g_layer, px, w, h, true);
            MemFree(px);
        }
    } else {
        renderer_draw(L, pixels, brightness);
    }
    EndDrawing();
}

void renderer_close_window(void) {
    if (g_layer) {
        if (g_layer_rt.id) UnloadRenderTexture(g_layer_rt);
        memset(&g_layer_rt, 0, sizeof(g_layer_rt));
        wlayer_destroy(g_layer);
        g_layer = NULL;
    }
    CloseWindow();
}

/* Pointer input from raylib, or from the layer surface (scaled to buffer pixels). */
static Vector2 in_mouse(void) {
    if (g_layer) {
        float x = -1.0f, y = -1.0f;
        wlayer_pointer(g_layer, &x, &y);
        return (Vector2){x * (float)g_layer_scale, y * (float)g_layer_scale};
    }
    return GetMousePosition();
}
static bool in_pressed(int b) { return g_layer ? wlayer_button_pressed(g_layer, b) : IsMouseButtonPressed(b); }
static bool in_released(int b) { return g_layer ? wlayer_button_released(g_layer, b) : IsMouseButtonReleased(b); }
bool renderer_key_pressed(int key) { return g_layer ? wlayer_key_pressed(g_layer, key) : IsKeyPressed(key); }
bool renderer_key_down(int key) { return g_layer ? wlayer_key_down(g_layer, key) : IsKeyDown(key); }
static Vector2 in_window_pos(void) { return g_layer ? (Vector2){0.0f, 0.0f} : GetWindowPosition(); }

MarkeeLayout renderer_init_window_ex(int width, int height, float zoom,
                                     MarkeePixelShape pixel_shape,
                                     const char *host, uint16_t port,
                                     float override_dpi,
                                     const MarkeeWindowOpts *opts) {
    MarkeeWindowOpts def = {0};
    if (!opts) opts = &def;

    SetTraceLogLevel(LOG_WARNING);
    if (opts->layer_shell != MARKEE_LAYER_OFF) {
        char ltitle[160];
        snprintf(ltitle, sizeof(ltitle), "markee — %dx%d LED Display", width, height);
        MarkeeLayout layered;
        if (layer_init(width, height, zoom, pixel_shape, override_dpi, opts, ltitle, &layered)) return layered;
    }
    unsigned int flags = FLAG_WINDOW_HIGHDPI | FLAG_MSAA_4X_HINT;
    if (opts->always_on_top) {
        flags |= FLAG_WINDOW_TOPMOST;
    }
    if (opts->borderless) {
        flags |= FLAG_WINDOW_UNDECORATED | FLAG_WINDOW_TRANSPARENT;
    }
    SetConfigFlags(flags);

    /* Initial window using fallback DPI so GLFW initializes monitor metrics cleanly */
    MarkeeLayout initial = renderer_compute_layout(width, height, zoom, pixel_shape, override_dpi, 0, 0);
    initial.borderless = opts->borderless;
    renderer_apply_borderless_margins(&initial);

    char title[160];
    snprintf(title, sizeof(title), "markee — %dx%d LED Display (http://%s:%u)",
             width, height, host ? host : MARKEE_DEFAULT_HOST, (unsigned)port);

#if defined(__linux__)
    /* GLFW's X11 backend only finds the diagonal resize cursors through an Xcursor theme, and it looks one
     * up only when XCURSOR_THEME (or the Xcursor.theme resource) names it. Hyprland/XWayland sessions
     * often leave it unset, so SetMouseCursor(MOUSE_CURSOR_RESIZE_NWSE/NESW) fails with GLFW error 65547
     * "Standard cursor shape unavailable". Fall back to the system "default" theme. */
    const char *xcursor_theme = getenv("XCURSOR_THEME");
    if (!xcursor_theme || !*xcursor_theme) {
        setenv("XCURSOR_THEME", "default", 1);
    }
#endif
    InitWindow(initial.window_w, initial.window_h, title);
#if defined(__linux__)
    linux_set_x11_wm_class(opts->borderless);
#endif
    SetTargetFPS(MARKEE_REFRESH_HZ);

    int monitor = GetCurrentMonitor();
    int mon_w = GetMonitorWidth(monitor);
    int mon_h = GetMonitorHeight(monitor);
    int phys_w_mm = GetMonitorPhysicalWidth(monitor);

    MarkeeLayout layout = renderer_compute_layout(width, height, zoom, pixel_shape, override_dpi, mon_w, phys_w_mm);
    layout.borderless = opts->borderless;
    layout.case_theme = opts->case_theme;
    renderer_apply_borderless_margins(&layout);
    if (layout.window_w != initial.window_w || layout.window_h != initial.window_h) {
        SetWindowSize(layout.window_w, layout.window_h);
    }

    if (opts->has_position || (mon_w > 0 && mon_h > 0)) {
        int px = 0, py = 0;
        if (opts->borderless) {
            /* In borderless mode the outer window includes transparent drop-shadow padding
             * (body_x, body_y) around the visible molded enclosure (body_w, body_h).
             * Align coordinates and screen edges to the visible graphics frame itself. */
            int inset_x = (int)roundf(layout.body_x);
            int inset_y = (int)roundf(layout.body_y);
            renderer_compute_window_position(mon_w, mon_h,
                                             (int)roundf(layout.body_w),
                                             (int)roundf(layout.body_h),
                                             opts, &px, &py);
            px -= inset_x;
            py -= inset_y;
        } else {
            renderer_compute_window_position(mon_w, mon_h, layout.window_w, layout.window_h,
                                             opts, &px, &py);
        }
        SetWindowPosition(px, py);
    }

#if defined(__linux__)
    if (opts->borderless) {
        if (!linux_hyprland_apply_borderless()) {
            /* XWayland may finish mapping the window a few frames after InitWindow(). */
            g_hypr_borderless_retries = 60;
        } else {
            g_hypr_borderless_retries = 0;
        }
    } else {
        g_hypr_borderless_retries = 0;
    }
#endif

    printf("Display calibrated: %dx%d LEDs, zoom=%.2fx, pixels=%s, case=%s, monitor=%dx%d (%d mm physical), "
           "logical DPI=%.1f, LED matrix=%.1fx%.1f pts (%.2f\" wide), refresh=%d Hz%s%s\n",
           layout.width, layout.height, layout.zoom,
           renderer_pixel_shape_name(layout.pixel_shape),
           renderer_case_theme_name(layout.case_theme),
           mon_w, mon_h, phys_w_mm, layout.dpi,
           layout.matrix_w, layout.matrix_h, layout.matrix_w / layout.dpi,
           MARKEE_REFRESH_HZ,
           opts->always_on_top ? ", always-on-top" : "",
           opts->borderless ? ", borderless" : "");
    fflush(stdout);

    return layout;
}

void renderer_set_always_on_top(bool enabled) {
    if (g_layer) {
        MarkeeLayerShell k = g_layer_kind;
        if (enabled && k < MARKEE_LAYER_TOP) k = MARKEE_LAYER_TOP;
        if (!enabled && k >= MARKEE_LAYER_TOP) k = MARKEE_LAYER_BOTTOM;
        wlayer_set_layer(g_layer, layer_protocol_value(k));
        return;
    }
    if (enabled) {
        SetWindowState(FLAG_WINDOW_TOPMOST);
    } else {
        ClearWindowState(FLAG_WINDOW_TOPMOST);
    }
}

bool renderer_set_zoom(MarkeeLayout *L, float new_zoom) {
    if (!L || g_layer) return false;
    float z = roundf(new_zoom * 100.0f) / 100.0f;
    if (z < MARKEE_MIN_ZOOM) z = MARKEE_MIN_ZOOM;
    if (z > MARKEE_MAX_ZOOM) z = MARKEE_MAX_ZOOM;
    if (fabsf(z - L->zoom) < 0.005f) return false;

    Vector2 wp = GetWindowPosition();
    float cx = wp.x + L->body_x + L->body_w * 0.5f;
    float cy = wp.y + L->body_y + L->body_h * 0.5f;

    MarkeeLayout next = renderer_compute_layout(L->width, L->height, z,
                                                L->pixel_shape, L->dpi, 0, 0);
    next.borderless = L->borderless;
    next.case_theme = L->case_theme;
    renderer_apply_borderless_margins(&next);

    int nx = (int)roundf(cx - (next.body_x + next.body_w * 0.5f));
    int ny = (int)roundf(cy - (next.body_y + next.body_h * 0.5f));
    if (next.window_w != L->window_w || next.window_h != L->window_h) {
        SetWindowSize(next.window_w, next.window_h);
    }
    if (nx != (int)roundf(wp.x) || ny != (int)roundf(wp.y)) {
        SetWindowPosition(nx, ny);
    }
    *L = next;
    return true;
}

static bool g_borderless_drag_moved = false;

typedef enum {
    RESIZE_NONE = 0,
    RESIZE_TL,
    RESIZE_TR,
    RESIZE_BL,
    RESIZE_BR
} ResizeCorner;

static ResizeCorner hit_resize_corner(const MarkeeLayout *L, Vector2 mp) {
    if (!L || mp.x < 0.0f || mp.y < 0.0f ||
        mp.x > (float)L->window_w || mp.y > (float)L->window_h) {
        return RESIZE_NONE;
    }
    float r = fmaxf(12.0f, fminf(24.0f, L->body_h * 0.22f));
    bool near_left   = mp.x <= L->body_x + r;
    bool near_right  = mp.x >= L->body_x + L->body_w - r;
    bool near_top    = mp.y <= L->body_y + r;
    bool near_bottom = mp.y >= L->body_y + L->body_h - r;

    if (near_top && near_left)     return RESIZE_TL;
    if (near_top && near_right)    return RESIZE_TR;
    if (near_bottom && near_left)  return RESIZE_BL;
    if (near_bottom && near_right) return RESIZE_BR;
    return RESIZE_NONE;
}

float renderer_compute_resize_zoom(float unit_body_w, float unit_body_h,
                                   float want_w, float want_h) {
    float denom = unit_body_w * unit_body_w + unit_body_h * unit_body_h;
    if (unit_body_w <= 0.0f || unit_body_h <= 0.0f || denom <= 0.0f) {
        return MARKEE_DEFAULT_ZOOM;
    }
    /* Project desired span onto the enclosure aspect-ratio diagonal. */
    float z = (want_w * unit_body_w + want_h * unit_body_h) / denom;
    z = roundf(z * 100.0f) / 100.0f;
    if (z < MARKEE_MIN_ZOOM) z = MARKEE_MIN_ZOOM;
    if (z > MARKEE_MAX_ZOOM) z = MARKEE_MAX_ZOOM;
    return z;
}

bool renderer_handle_resize(MarkeeLayout *L, bool *out_finished) {
    static ResizeCorner active = RESIZE_NONE;
    static float anchor_x = 0.0f, anchor_y = 0.0f;
    static float grab_dx = 0.0f, grab_dy = 0.0f;
    static float unit_body_w = 0.0f, unit_body_h = 0.0f;
    static float start_zoom = 1.0f;
    static int cur_cursor = MOUSE_CURSOR_DEFAULT;

    if (out_finished) *out_finished = false;
    if (!L || g_layer) {  /* a layer surface is placed by anchors and has no resize handles */
        active = RESIZE_NONE;
        return false;
    }

    Vector2 mp = GetMousePosition();
    ResizeCorner corner = (active != RESIZE_NONE) ? active : hit_resize_corner(L, mp);
    int want_cursor = MOUSE_CURSOR_DEFAULT;
    if (corner == RESIZE_TL || corner == RESIZE_BR) {
        want_cursor = MOUSE_CURSOR_RESIZE_NWSE;
    } else if (corner == RESIZE_TR || corner == RESIZE_BL) {
        want_cursor = MOUSE_CURSOR_RESIZE_NESW;
    }
    if (want_cursor != cur_cursor) {
        SetMouseCursor(want_cursor);
        cur_cursor = want_cursor;
    }

    if (active == RESIZE_NONE && IsMouseButtonPressed(MOUSE_BUTTON_LEFT) && corner != RESIZE_NONE) {
        Vector2 wp = GetWindowPosition();
        float sx = wp.x + mp.x;
        float sy = wp.y + mp.y;
        float b_left   = wp.x + L->body_x;
        float b_right  = b_left + L->body_w;
        float b_top    = wp.y + L->body_y;
        float b_bottom = b_top + L->body_h;

        active = corner;
        start_zoom = L->zoom;
        unit_body_w = L->body_w / L->zoom;
        unit_body_h = L->body_h / L->zoom;
        g_borderless_drag_moved = true;

        switch (corner) {
            case RESIZE_BR:
                anchor_x = b_left;  anchor_y = b_top;
                grab_dx = sx - b_right; grab_dy = sy - b_bottom;
                break;
            case RESIZE_BL:
                anchor_x = b_right; anchor_y = b_top;
                grab_dx = sx - b_left;  grab_dy = sy - b_bottom;
                break;
            case RESIZE_TR:
                anchor_x = b_left;  anchor_y = b_bottom;
                grab_dx = sx - b_right; grab_dy = sy - b_top;
                break;
            case RESIZE_TL:
                anchor_x = b_right; anchor_y = b_bottom;
                grab_dx = sx - b_left;  grab_dy = sy - b_top;
                break;
            default:
                break;
        }
        return true;
    }

    if (active != RESIZE_NONE) {
        if (IsMouseButtonDown(MOUSE_BUTTON_LEFT)) {
            Vector2 wp = GetWindowPosition();
            float cx = wp.x + mp.x - grab_dx;
            float cy = wp.y + mp.y - grab_dy;
            float want_w = (active == RESIZE_BR || active == RESIZE_TR) ? (cx - anchor_x) : (anchor_x - cx);
            float want_h = (active == RESIZE_BR || active == RESIZE_BL) ? (cy - anchor_y) : (anchor_y - cy);
            float new_zoom = renderer_compute_resize_zoom(unit_body_w, unit_body_h, want_w, want_h);

            if (fabsf(new_zoom - L->zoom) >= 0.005f) {
                MarkeeLayout next = renderer_compute_layout(L->width, L->height, new_zoom,
                                                            L->pixel_shape, L->dpi, 0, 0);
                next.borderless = L->borderless;
                next.case_theme = L->case_theme;
                renderer_apply_borderless_margins(&next);

                int nx = (int)roundf((active == RESIZE_BR || active == RESIZE_TR)
                                         ? (anchor_x - next.body_x)
                                         : (anchor_x - (next.body_x + next.body_w)));
                int ny = (int)roundf((active == RESIZE_BR || active == RESIZE_BL)
                                         ? (anchor_y - next.body_y)
                                         : (anchor_y - (next.body_y + next.body_h)));

                if (next.window_w != L->window_w || next.window_h != L->window_h) {
                    SetWindowSize(next.window_w, next.window_h);
                }
                if (nx != (int)roundf(wp.x) || ny != (int)roundf(wp.y)) {
                    SetWindowPosition(nx, ny);
                }
                *L = next;
            }
            return true;
        } else {
            bool changed = fabsf(L->zoom - start_zoom) >= 0.005f;
            active = RESIZE_NONE;
            if (out_finished) *out_finished = changed;
            return false;
        }
    }

    return false;
}

bool renderer_handle_drag(const MarkeeLayout *L) {
    static bool dragging = false;
    static Vector2 grab_offset = {0.0f, 0.0f};

    if (!L || !L->borderless || g_layer) {
        dragging = false;
        g_borderless_drag_moved = false;
        return false;
    }

    if (IsMouseButtonPressed(MOUSE_BUTTON_LEFT)) {
        g_borderless_drag_moved = false;
        Vector2 mp = GetMousePosition();
        Rectangle body = {L->body_x, L->body_y, L->body_w, L->body_h};
        if (CheckCollisionPointRec(mp, body)) {
            dragging = true;
            grab_offset = mp;
        }
    }

    if (dragging) {
        if (IsMouseButtonDown(MOUSE_BUTTON_LEFT)) {
            Vector2 wp = GetWindowPosition();
            Vector2 mp = GetMousePosition();
            int nx = (int)roundf(wp.x + mp.x - grab_offset.x);
            int ny = (int)roundf(wp.y + mp.y - grab_offset.y);
            if (nx != (int)roundf(wp.x) || ny != (int)roundf(wp.y)) {
                SetWindowPosition(nx, ny);
                g_borderless_drag_moved = true;
            }
        } else {
            dragging = false;
        }
    }

    return dragging;
}

int renderer_poll_click(const MarkeeLayout *L, int *out_x, int *out_y, const char **out_btn) {
    static bool left_down = false;
    static Vector2 left_start = {0.0f, 0.0f};
    static bool right_down = false;
    static Vector2 right_start = {0.0f, 0.0f};

    if (out_x) *out_x = -1;
    if (out_y) *out_y = -1;
    if (out_btn) *out_btn = "";
    if (!L) return 0;

    Vector2 wp = in_window_pos();
    if (in_pressed(MOUSE_BUTTON_LEFT)) {
        left_down = true;
        Vector2 p = in_mouse();
        left_start = (Vector2){wp.x + p.x, wp.y + p.y};
    }
    if (in_pressed(MOUSE_BUTTON_RIGHT)) {
        right_down = true;
        Vector2 p = in_mouse();
        right_start = (Vector2){wp.x + p.x, wp.y + p.y};
    }

    bool clicked = false;
    Vector2 mp = {0.0f, 0.0f};
    const char *btn = "left";

    if (left_down && in_released(MOUSE_BUTTON_LEFT)) {
        left_down = false;
        bool moved = g_borderless_drag_moved;
        g_borderless_drag_moved = false;
        mp = in_mouse();
        float dx = (wp.x + mp.x) - left_start.x;
        float dy = (wp.y + mp.y) - left_start.y;
        if (!moved && dx * dx + dy * dy <= 36.0f) {
            clicked = true;
            btn = "left";
        }
    } else if (right_down && in_released(MOUSE_BUTTON_RIGHT)) {
        right_down = false;
        mp = in_mouse();
        float dx = (wp.x + mp.x) - right_start.x;
        float dy = (wp.y + mp.y) - right_start.y;
        if (dx * dx + dy * dy <= 36.0f) {
            clicked = true;
            btn = "right";
        }
    }

    if (!clicked) return 0;
    if (out_btn) *out_btn = btn;

    Rectangle matrix = {L->matrix_x, L->matrix_y, L->matrix_w, L->matrix_h};
    if (CheckCollisionPointRec(mp, matrix) && L->cell_pitch > 0.0f) {
        int gx = (int)floorf((mp.x - L->matrix_x) / L->cell_pitch);
        int gy = (int)floorf((mp.y - L->matrix_y) / L->cell_pitch);
        if (gx < 0) gx = 0;
        if (gx >= L->width) gx = L->width - 1;
        if (gy < 0) gy = 0;
        if (gy >= L->height) gy = L->height - 1;
        if (out_x) *out_x = gx;
        if (out_y) *out_y = gy;
        return 1;
    }

    Rectangle body = {L->body_x, L->body_y, L->body_w, L->body_h};
    if (CheckCollisionPointRec(mp, body)) {
        return 2;
    }
    return 0;
}

static uint8_t clamp_u8(int v) {
    if (v < 0) return 0;
    if (v > 255) return 255;
    return (uint8_t)v;
}

static float scale_roundness(float base_roundness, float ref_short_side, float actual_w, float actual_h) {
    float short_side = actual_w < actual_h ? actual_w : actual_h;
    if (short_side <= 0.0f) return base_roundness;
    float r = base_roundness * (ref_short_side / short_side);
    if (r > 0.5f) r = 0.5f;
    if (r < 0.01f) r = 0.01f;
    return r;
}

/* What each pixel-style painter gets: the layout, the frame, and the recessed cavity behind it. */
typedef struct {
    const MarkeeLayout *L;
    const uint8_t *pixels;
    float bright; /* 0..1 */
    Rectangle cavity;
    float cavity_r;
} MatrixPaint;

/* square and circle: LED dies behind a smoked diffuser */
static void draw_leds(const MatrixPaint *p) {
    const MarkeeLayout *L = p->L;
    const uint8_t *pixels = p->pixels;
    const float bright = p->bright;
    const int w = L->width;
    const int h = L->height;
    const float pitch = L->cell_pitch;
    const float led_size = pitch * 0.72f;
    const float led_inset = (pitch - led_size) * 0.5f;
    const float core_size = led_size * 0.46f;
    const float core_inset = (pitch - core_size) * 0.5f;
    const float circle_r = fmaxf(0.5f, pitch * 0.38f);
    const float circle_core_r = circle_r * 0.46f;
    const bool is_circle = (L->pixel_shape == MARKEE_PIXEL_CIRCLE);
    const bool detailed = (pitch >= 3.0f);

    /* Pass A: Unlit diffuser cells */
    const Color unlit = {20, 22, 26, 255};
    for (int y = 0; y < h; y++) {
        float cell_y = L->matrix_y + (float)y * pitch;
        float cy = cell_y + pitch * 0.5f;
        float py = cell_y + led_inset;
        for (int x = 0; x < w; x++) {
            float cell_x = L->matrix_x + (float)x * pitch;
            if (is_circle) {
                DrawCircleV((Vector2){cell_x + pitch * 0.5f, cy}, circle_r, unlit);
            } else if (detailed) {
                DrawRectangleRounded((Rectangle){cell_x + led_inset, py, led_size, led_size}, 0.28f, 4, unlit);
            } else {
                DrawRectangleRec((Rectangle){cell_x + led_inset, py, fmaxf(1.0f, led_size), fmaxf(1.0f, led_size)}, unlit);
            }
        }
    }

    /* Pass B: Soft polycarbonate diffuser halos for lit pixels */
    if (bright > 0.0f && detailed) {
        for (int y = 0; y < h; y++) {
            float cy = L->matrix_y + ((float)y + 0.5f) * pitch;
            for (int x = 0; x < w; x++) {
                size_t idx = ((size_t)y * (size_t)w + (size_t)x) * 3;
                uint8_t r = (uint8_t)roundf((float)pixels[idx + 0] * bright);
                uint8_t g = (uint8_t)roundf((float)pixels[idx + 1] * bright);
                uint8_t b = (uint8_t)roundf((float)pixels[idx + 2] * bright);

                int maxc = r > g ? (r > b ? r : b) : (g > b ? g : b);
                if (maxc < 10) continue;

                float cx = L->matrix_x + ((float)x + 0.5f) * pitch;
                unsigned char halo_alpha = (unsigned char)(18 + (maxc * 52) / 255);
                DrawCircleV((Vector2){cx, cy}, pitch * 0.88f, (Color){r, g, b, halo_alpha});
            }
        }
    }

    /* Pass C: Illuminated LED dies */
    if (bright > 0.0f) {
        for (int y = 0; y < h; y++) {
            float cell_y = L->matrix_y + (float)y * pitch;
            float cy = cell_y + pitch * 0.5f;
            for (int x = 0; x < w; x++) {
                size_t idx = ((size_t)y * (size_t)w + (size_t)x) * 3;
                uint8_t r = (uint8_t)roundf((float)pixels[idx + 0] * bright);
                uint8_t g = (uint8_t)roundf((float)pixels[idx + 1] * bright);
                uint8_t b = (uint8_t)roundf((float)pixels[idx + 2] * bright);

                if (r == 0 && g == 0 && b == 0) continue;

                float cell_x = L->matrix_x + (float)x * pitch;

                Color led_col = {
                    clamp_u8(r + (20 * (255 - r)) / 2550),
                    clamp_u8(g + (22 * (255 - g)) / 2550),
                    clamp_u8(b + (26 * (255 - b)) / 2550),
                    255
                };

                if (is_circle) {
                    Vector2 center = {cell_x + pitch * 0.5f, cy};
                    DrawCircleV(center, circle_r, led_col);

                    if (detailed) {
                        int lum = (r * 3 + g * 6 + b) / 10;
                        if (lum > 70) {
                            int boost = (lum - 70) / 5;
                            Color core_col = {
                                clamp_u8(r + boost),
                                clamp_u8(g + boost),
                                clamp_u8(b + boost),
                                160
                            };
                            DrawCircleV(center, circle_core_r, core_col);
                        }
                    }
                } else if (detailed) {
                    DrawRectangleRounded(
                        (Rectangle){cell_x + led_inset, cell_y + led_inset, led_size, led_size},
                        0.28f, 4, led_col);

                    int lum = (r * 3 + g * 6 + b) / 10;
                    if (lum > 70) {
                        int boost = (lum - 70) / 5;
                        Color core_col = {
                            clamp_u8(r + boost),
                            clamp_u8(g + boost),
                            clamp_u8(b + boost),
                            160
                        };
                        DrawRectangleRounded(
                            (Rectangle){cell_x + core_inset, cell_y + core_inset, core_size, core_size},
                            0.45f, 4, core_col);
                    }
                } else {
                    DrawRectangleRec(
                        (Rectangle){cell_x + led_inset, cell_y + led_inset,
                                    fmaxf(1.0f, led_size), fmaxf(1.0f, led_size)},
                        led_col);
                }
            }
        }
    }

}

/* Pixel (x, y) scaled by the brightness setting. */
static void lit_rgb(const MatrixPaint *p, int x, int y, uint8_t *r, uint8_t *g, uint8_t *b) {
    size_t idx = ((size_t)y * (size_t)p->L->width + (size_t)x) * 3;
    *r = (uint8_t)roundf((float)p->pixels[idx + 0] * p->bright);
    *g = (uint8_t)roundf((float)p->pixels[idx + 1] * p->bright);
    *b = (uint8_t)roundf((float)p->pixels[idx + 2] * p->bright);
}

/* smd: bare 3-in-1 SMD chips on a black LED-wall tile; no diffuser, so no glow */
static void draw_smd(const MatrixPaint *p) {
    const MarkeeLayout *L = p->L;
    const float pitch = L->cell_pitch;
    const float chip = fmaxf(1.0f, pitch * 0.56f);
    const float inset = (pitch - chip) * 0.5f;
    const float edge = fmaxf(1.0f, pitch * 0.06f);

    DrawRectangleRounded(p->cavity, p->cavity_r, 8, (Color){4, 4, 5, 255});
    for (int y = 0; y < L->height; y++) {
        for (int x = 0; x < L->width; x++) {
            Rectangle c = {L->matrix_x + (float)x * pitch + inset, L->matrix_y + (float)y * pitch + inset, chip, chip};
            uint8_t r, g, b;
            lit_rgb(p, x, y, &r, &g, &b);
            if ((r | g | b) == 0) {
                DrawRectangleRec(c, (Color){26, 26, 28, 255});
                continue;
            }
            DrawRectangleRec(c, (Color){r, g, b, 255});
            if (pitch >= 6.0f) DrawRectangleLinesEx(c, edge, (Color){0, 0, 0, 90}); /* package edge */
        }
    }
}

/* bulb: big diffused round LEDs, like a marquee sign: a milky lens and a wide glow */
static void draw_bulb(const MatrixPaint *p) {
    const MarkeeLayout *L = p->L;
    const float pitch = L->cell_pitch;
    const float lens_r = fmaxf(0.5f, pitch * 0.44f);
    const bool detailed = (pitch >= 3.0f);

    for (int pass = 0; pass < 2; pass++) { /* 0: glows, 1: lenses on top */
        for (int y = 0; y < L->height; y++) {
            for (int x = 0; x < L->width; x++) {
                Vector2 c = {L->matrix_x + ((float)x + 0.5f) * pitch, L->matrix_y + ((float)y + 0.5f) * pitch};
                uint8_t r, g, b;
                lit_rgb(p, x, y, &r, &g, &b);
                int maxc = r > g ? (r > b ? r : b) : (g > b ? g : b);
                if (pass == 0) {
                    if (detailed && maxc >= 10) {
                        DrawCircleV(c, pitch * 1.25f, (Color){r, g, b, (unsigned char)(24 + maxc * 56 / 255)});
                    }
                    continue;
                }
                if (maxc == 0) {
                    DrawCircleV(c, lens_r, (Color){34, 32, 30, 255});
                    if (detailed) DrawCircleLinesV(c, lens_r, (Color){54, 52, 48, 255});
                    continue;
                }
                /* the milky lens scatters some white into the colour */
                int milk = maxc * 38 / 255;
                DrawCircleV(c, lens_r, (Color){clamp_u8(r + milk), clamp_u8(g + milk), clamp_u8(b + milk), 255});
                if (detailed) {
                    int hot = maxc * 110 / 255;
                    DrawCircleV(c, lens_r * 0.5f, (Color){clamp_u8(r + hot), clamp_u8(g + hot), clamp_u8(b + hot), 200});
                }
            }
        }
    }
}

static int luma(uint8_t r, uint8_t g, uint8_t b) {
    return (r * 3 + g * 6 + b) / 10;
}

/* lcd: a monochrome STN LCD. Brighter pixels are darker segments on a yellow-green backlight, each
 * casting a faint shadow on the reflector behind it; colour is ignored and brightness dims the backlight. */
static void draw_lcd(const MatrixPaint *p) {
    const MarkeeLayout *L = p->L;
    const float pitch = L->cell_pitch;
    const float seg = fmaxf(1.0f, pitch * 0.9f);
    const float inset = (pitch - seg) * 0.5f;
    const float shadow = pitch * 0.12f;
    const float k = 0.25f + 0.75f * p->bright;

    DrawRectangleRounded(p->cavity, p->cavity_r, 8,
                         (Color){(unsigned char)(150 * k), (unsigned char)(168 * k), (unsigned char)(120 * k), 255});
    for (int pass = 0; pass < 2; pass++) { /* 0: shadows, 1: segments */
        for (int y = 0; y < L->height; y++) {
            for (int x = 0; x < L->width; x++) {
                const uint8_t *px = &p->pixels[((size_t)y * (size_t)L->width + (size_t)x) * 3];
                int lum = luma(px[0], px[1], px[2]);
                Rectangle c = {L->matrix_x + (float)x * pitch + inset, L->matrix_y + (float)y * pitch + inset, seg, seg};
                if (pass == 0) {
                    if (lum > 0) {
                        c.x += shadow;
                        c.y += shadow;
                        DrawRectangleRec(c, (Color){0, 0, 0, (unsigned char)(lum * 50 / 255)});
                    }
                    continue;
                }
                /* off segments stay faintly visible, as on a real panel */
                DrawRectangleRec(c, (Color){38, 46, 30, (unsigned char)(12 + lum * 218 / 255)});
            }
        }
    }
}

/* vfd: a vacuum-fluorescent dot matrix: teal-cyan phosphor dots glowing behind a fine wire mesh;
 * colour is ignored (luma only), as a VFD has a single phosphor */
static void draw_vfd(const MatrixPaint *p) {
    const MarkeeLayout *L = p->L;
    const float pitch = L->cell_pitch;
    const float dot = fmaxf(1.0f, pitch * 0.66f);
    const float inset = (pitch - dot) * 0.5f;
    const bool detailed = (pitch >= 4.0f);

    DrawRectangleRounded(p->cavity, p->cavity_r, 8, (Color){6, 14, 14, 255});
    for (int pass = 0; pass < 2; pass++) { /* 0: glows, 1: dots */
        for (int y = 0; y < L->height; y++) {
            for (int x = 0; x < L->width; x++) {
                uint8_t r, g, b;
                lit_rgb(p, x, y, &r, &g, &b);
                int lum = luma(r, g, b);
                float cx = L->matrix_x + (float)x * pitch, cy = L->matrix_y + (float)y * pitch;
                if (pass == 0) {
                    if (detailed && lum >= 10) {
                        DrawCircleV((Vector2){cx + pitch * 0.5f, cy + pitch * 0.5f}, pitch * 0.8f,
                                    (Color){60, 255, 210, (unsigned char)(10 + lum * 45 / 255)});
                    }
                    continue;
                }
                Rectangle c = {cx + inset, cy + inset, dot, dot};
                if (lum == 0) {
                    DrawRectangleRounded(c, 0.3f, 4, (Color){14, 32, 30, 255});
                    continue;
                }
                float k = 0.1f + 0.9f * sqrtf((float)lum / 255.0f); /* phosphor is bright even when driven low */
                DrawRectangleRounded(c, 0.3f, 4, (Color){(unsigned char)(60 * k), (unsigned char)(255 * k), (unsigned char)(210 * k), 255});
                if (detailed && lum > 140) { /* hot phosphor saturates toward white */
                    unsigned char a = (unsigned char)((lum - 140) * 120 / 115);
                    float core = dot * 0.5f;
                    DrawRectangleRounded((Rectangle){c.x + (dot - core) * 0.5f, c.y + (dot - core) * 0.5f, core, core},
                                         0.4f, 4, (Color){220, 255, 245, a});
                }
            }
        }
    }
    /* the control-grid mesh sits in front of the phosphor, two wires per cell */
    if (detailed) {
        const float t = fmaxf(1.0f, pitch * 0.05f);
        const Color wire = {0, 0, 0, 34};
        for (int i = 0; i <= L->width * 2; i++) {
            float x = L->matrix_x + (float)i * pitch * 0.5f;
            DrawLineEx((Vector2){x, L->matrix_y}, (Vector2){x, L->matrix_y + L->matrix_h}, t, wire);
        }
        for (int i = 0; i <= L->height * 2; i++) {
            float y = L->matrix_y + (float)i * pitch * 0.5f;
            DrawLineEx((Vector2){L->matrix_x, y}, (Vector2){L->matrix_x + L->matrix_w, y}, t, wire);
        }
    }
}

float renderer_fade_step(float cur, float target, float dt, float rise_s, float fall_s) {
    float tau = target > cur ? rise_s : fall_s;
    if (dt <= 0.0f) return cur;
    if (tau <= 0.0f) return target;
    return cur + (target - cur) * (1.0f - expf(-dt / tau));
}

/* A per-pixel float buffer for styles that animate between frames; zeroed when the size changes. */
static float *anim_buffer(float **buf, size_t *len, size_t n) {
    if (*len != n) {
        float *nb = realloc(*buf, n * sizeof(float));
        if (!nb) return NULL;
        memset(nb, 0, n * sizeof(float));
        *buf = nb;
        *len = n;
    }
    return *buf;
}

/* incandescent: filament bulbs in sockets, like an old scoreboard. A warm filter tints every colour,
 * and each bulb heats in ~50 ms and cools in ~180 ms instead of switching instantly. */
static void draw_incandescent(const MatrixPaint *p) {
    static float *heat;
    static size_t heat_len;
    const MarkeeLayout *L = p->L;
    const float pitch = L->cell_pitch;
    const bool detailed = (pitch >= 3.0f);
    const size_t n = (size_t)L->width * (size_t)L->height * 3;
    float *h = anim_buffer(&heat, &heat_len, n);
    if (!h) {
        draw_leds(p);
        return;
    }
    const float dt = fminf(GetFrameTime(), 0.1f);

    for (int pass = 0; pass < 3; pass++) { /* 0: sockets, 1: glows (and heat update), 2: bulbs */
        for (int y = 0; y < L->height; y++) {
            for (int x = 0; x < L->width; x++) {
                Vector2 c = {L->matrix_x + ((float)x + 0.5f) * pitch, L->matrix_y + ((float)y + 0.5f) * pitch};
                if (pass == 0) {
                    DrawCircleV(c, pitch * 0.45f, (Color){44, 42, 40, 255});
                    DrawCircleV(c, pitch * 0.37f, (Color){20, 19, 18, 255});
                    continue;
                }
                float *hp = &h[((size_t)y * (size_t)L->width + (size_t)x) * 3];
                if (pass == 1) {
                    uint8_t r, g, b;
                    lit_rgb(p, x, y, &r, &g, &b);
                    hp[0] = renderer_fade_step(hp[0], (float)r / 255.0f, dt, 0.05f, 0.18f);
                    hp[1] = renderer_fade_step(hp[1], (float)g / 255.0f, dt, 0.05f, 0.18f);
                    hp[2] = renderer_fade_step(hp[2], (float)b / 255.0f, dt, 0.05f, 0.18f);
                }
                float m = fmaxf(hp[0], fmaxf(hp[1], hp[2]));
                if (m < 0.02f) continue;
                /* warm filter: white comes out as a 2700 K-ish warm white */
                unsigned char r = (unsigned char)(255.0f * hp[0]);
                unsigned char g = (unsigned char)(219.0f * hp[1]);
                unsigned char b = (unsigned char)(158.0f * hp[2]);
                if (pass == 1) {
                    if (detailed) DrawCircleV(c, pitch * 1.05f, (Color){r, g, b, (unsigned char)(20 + 70 * m)});
                    continue;
                }
                DrawCircleV(c, pitch * 0.34f, (Color){r, g, b, 255});
                if (detailed && m > 0.15f) { /* the glowing filament */
                    unsigned char a = (unsigned char)(255 * m);
                    float fw = pitch * 0.14f;
                    DrawLineEx((Vector2){c.x - fw, c.y}, (Vector2){c.x + fw, c.y}, fmaxf(1.0f, pitch * 0.07f),
                               (Color){255, 246, 220, a});
                }
            }
        }
    }
}

/* Cheap per-pixel noise in 0..1 for flicker. */
static float hash01(int x, int y, unsigned frame) {
    uint32_t h = (uint32_t)x * 73856093u ^ (uint32_t)y * 19349663u ^ frame * 83492791u;
    h ^= h >> 13;
    h *= 0x5bd1e995u;
    h ^= h >> 15;
    return (float)(h & 1023u) / 1023.0f;
}

/* plasma: a neon-orange gas-plasma panel: round-cornered cells, a heavy glow, and a faint flicker;
 * colour is ignored (luma only), as neon gas has one colour */
static void draw_plasma(const MatrixPaint *p) {
    const MarkeeLayout *L = p->L;
    const float pitch = L->cell_pitch;
    const float cell = fmaxf(1.0f, pitch * 0.74f);
    const float inset = (pitch - cell) * 0.5f;
    const bool detailed = (pitch >= 3.0f);
    const unsigned frame = (unsigned)(GetTime() * 30.0);

    DrawRectangleRounded(p->cavity, p->cavity_r, 8, (Color){10, 4, 3, 255});
    for (int pass = 0; pass < 2; pass++) { /* 0: glows, 1: cells */
        for (int y = 0; y < L->height; y++) {
            for (int x = 0; x < L->width; x++) {
                uint8_t r, g, b;
                lit_rgb(p, x, y, &r, &g, &b);
                float k = (float)luma(r, g, b) / 255.0f * (0.95f + 0.05f * hash01(x, y, frame));
                float cx = L->matrix_x + (float)x * pitch, cy = L->matrix_y + (float)y * pitch;
                if (pass == 0) {
                    if (detailed && k > 0.04f) {
                        DrawCircleV((Vector2){cx + pitch * 0.5f, cy + pitch * 0.5f}, pitch * 1.15f,
                                    (Color){255, 90, 20, (unsigned char)(14 + 70 * k)});
                    }
                    continue;
                }
                Rectangle c = {cx + inset, cy + inset, cell, cell};
                if (k <= 0.0f) {
                    DrawRectangleRounded(c, 0.5f, 4, (Color){28, 10, 7, 255});
                    continue;
                }
                float v = 0.12f + 0.88f * sqrtf(k);
                DrawRectangleRounded(c, 0.5f, 4, (Color){(unsigned char)(255 * v), (unsigned char)(96 * v), (unsigned char)(28 * v), 255});
                if (detailed && k > 0.6f) { /* the hottest gas glows yellow-white at the core */
                    float core = cell * 0.5f;
                    DrawRectangleRounded((Rectangle){c.x + (cell - core) * 0.5f, c.y + (cell - core) * 0.5f, core, core},
                                         0.5f, 4, (Color){255, 196, 130, (unsigned char)(300 * (k - 0.6f))});
                }
            }
        }
    }
}

/* crt: a colour CRT: each pixel is an RGB aperture-grille triad with a dark scanline gap below it,
 * a soft bloom around bright pixels, and a vignette toward the edges of the glass.
 * shortcut: flat glass and no afterglow; a fragment shader would add barrel distortion and phosphor decay. */
static void draw_crt(const MatrixPaint *p) {
    const MarkeeLayout *L = p->L;
    const float pitch = L->cell_pitch;
    const float line_h = fmaxf(1.0f, pitch * 0.78f);
    const bool detailed = (pitch >= 3.0f);
    const bool triads = (pitch >= 6.0f);
    const float stripe = pitch / 3.0f;

    DrawRectangleRounded(p->cavity, p->cavity_r, 8, (Color){14, 16, 16, 255});
    for (int pass = 0; pass < 2; pass++) { /* 0: bloom, 1: phosphor */
        for (int y = 0; y < L->height; y++) {
            for (int x = 0; x < L->width; x++) {
                uint8_t r, g, b;
                lit_rgb(p, x, y, &r, &g, &b);
                if ((r | g | b) == 0) continue;
                float cx = L->matrix_x + (float)x * pitch, cy = L->matrix_y + (float)y * pitch;
                if (pass == 0) {
                    int maxc = r > g ? (r > b ? r : b) : (g > b ? g : b);
                    if (detailed) {
                        float s = pitch * 0.3f;
                        DrawRectangleRec((Rectangle){cx - s, cy - s, pitch + 2 * s, pitch + 2 * s},
                                         (Color){r, g, b, (unsigned char)(maxc * 40 / 255)});
                    }
                    continue;
                }
                DrawRectangleRec((Rectangle){cx, cy, pitch, line_h}, (Color){r, g, b, 255});
                if (triads) { /* aperture-grille wires split each pixel into its three phosphor stripes */
                    const float wire = fmaxf(1.0f, pitch * 0.05f);
                    for (int s = 1; s <= 3; s++) {
                        DrawRectangleRec((Rectangle){cx + (float)s * stripe - wire, cy, wire, line_h}, (Color){0, 0, 0, 80});
                    }
                }
            }
        }
    }
    /* vignette: the glass darkens toward its edges */
    Rectangle v = p->cavity;
    const Color dark = {0, 0, 0, 120};
    int vw = (int)(v.width * 0.12f), vh = (int)(v.height * 0.2f);
    DrawRectangleGradientH((int)v.x, (int)v.y, vw, (int)v.height, dark, BLANK);
    DrawRectangleGradientH((int)(v.x + v.width) - vw, (int)v.y, vw, (int)v.height, BLANK, dark);
    DrawRectangleGradientV((int)v.x, (int)v.y, (int)v.width, vh, dark, BLANK);
    DrawRectangleGradientV((int)v.x, (int)(v.y + v.height) - vh, (int)v.width, vh, BLANK, dark);
}

/* flipdot: electromechanical flip discs, fluorescent yellow on one face and black on the other.
 * A pixel brighter than 25% shows yellow; a change flips the disc edge-on and over in ~80 ms.
 * Discs reflect room light rather than glowing, so brightness only dims them, like ambient light. */
static void draw_flipdot(const MatrixPaint *p) {
    static float *face;
    static size_t face_len;
    const MarkeeLayout *L = p->L;
    const float pitch = L->cell_pitch;
    const float disc_r = fmaxf(0.5f, pitch * 0.42f);
    const float housing = pitch * 0.94f;
    const float hinset = (pitch - housing) * 0.5f;
    const bool detailed = (pitch >= 4.0f);
    float *f = anim_buffer(&face, &face_len, (size_t)L->width * (size_t)L->height);
    if (!f) {
        draw_leds(p);
        return;
    }
    const float step = fminf(GetFrameTime(), 0.1f) / 0.08f;
    const float amb = 0.35f + 0.65f * p->bright;

    DrawRectangleRounded(p->cavity, p->cavity_r, 8, (Color){8, 8, 8, 255});
    for (int y = 0; y < L->height; y++) {
        for (int x = 0; x < L->width; x++) {
            const uint8_t *px = &p->pixels[((size_t)y * (size_t)L->width + (size_t)x) * 3];
            float target = luma(px[0], px[1], px[2]) > 64 ? 1.0f : 0.0f;
            float *t = &f[(size_t)y * (size_t)L->width + (size_t)x];
            *t = target > *t ? fminf(target, *t + step) : fmaxf(target, *t - step);

            float cx0 = L->matrix_x + (float)x * pitch, cy0 = L->matrix_y + (float)y * pitch;
            DrawRectangleRec((Rectangle){cx0 + hinset, cy0 + hinset, housing, housing},
                             (Color){(unsigned char)(34 * amb), (unsigned char)(34 * amb), (unsigned char)(34 * amb), 255});
            /* rotating about a vertical axle: the disc narrows to edge-on, then shows its other face */
            float rx = fmaxf(disc_r * 0.08f, disc_r * fabsf(cosf(*t * PI)));
            Color c = *t >= 0.5f
                ? (Color){(unsigned char)(228 * amb), (unsigned char)(218 * amb), (unsigned char)(40 * amb), 255}
                : (Color){(unsigned char)(16 * amb), (unsigned char)(16 * amb), (unsigned char)(16 * amb), 255};
            Vector2 c0 = {cx0 + pitch * 0.5f, cy0 + pitch * 0.5f};
            DrawEllipse((int)roundf(c0.x), (int)roundf(c0.y), rx, disc_r, c);
            if (detailed) {
                DrawLineEx((Vector2){c0.x, c0.y - disc_r * 1.05f}, (Vector2){c0.x, c0.y + disc_r * 1.05f},
                           fmaxf(1.0f, pitch * 0.04f), (Color){70, 70, 70, 160});
            }
        }
    }
}

void renderer_draw(const MarkeeLayout *L,
                   const uint8_t *pixels,
                   uint8_t brightness) {
    if (!L || !pixels) return;

#if defined(__linux__)
    if (g_hypr_borderless_retries > 0) {
        if (linux_hyprland_apply_borderless()) {
            g_hypr_borderless_retries = 0;
        } else {
            g_hypr_borderless_retries--;
        }
    }
#endif

    const float bright = (float)brightness / 100.0f;
    const float z = L->zoom;

    float body_r   = scale_roundness(0.22f, L->ref_body_h, L->body_w, L->body_h);
    float body_hi_r = scale_roundness(0.21f, L->ref_body_h, L->body_w - 3.0f, L->body_h - 3.5f);
    float shadow_r = scale_roundness(0.24f, L->ref_body_h, L->body_w, L->body_h);
    float ref_face_h = L->ref_body_h - roundf(L->dpi * z * 0.095f) * 2.0f;
    float bezel_r  = scale_roundness(0.18f, ref_face_h + 4.0f, L->face_w + 4.0f, L->face_h + 4.0f);
    float face_r   = scale_roundness(0.16f, ref_face_h, L->face_w, L->face_h);

    /* 1. Backdrop: transparent in --borderless floating widget mode, dark matte desk otherwise */
    if (L->borderless) {
        ClearBackground(BLANK);
    } else {
        ClearBackground((Color){26, 28, 33, 255});
    }

    /* 2. Soft layered drop shadow beneath the plastic casing */
    for (int s = 4; s >= 1; s--) {
        float spread = (float)s * 3.5f * z;
        Rectangle shadow = {
            L->body_x - spread * 0.45f,
            L->body_y + (float)s * 3.2f * z,
            L->body_w + spread * 0.9f,
            L->body_h + spread * 0.45f
        };
        unsigned char alpha = (unsigned char)(38 - s * 7);
        DrawRectangleRounded(shadow, shadow_r, 16, (Color){0, 0, 0, alpha});
    }

    /* 3. Molded PC/ABS plastic outer enclosure (themed palette) */
    MarkeeCaseTheme resolved_theme = (L->case_theme == MARKEE_CASE_AUTO)
                                         ? (g_system_dark_mode ? MARKEE_CASE_CHARCOAL : MARKEE_CASE_WHITE)
                                         : L->case_theme;
    Color shell_lower, shell_main, shell_hi, shell_contour, shell_bezel;
    switch (resolved_theme) {
        case MARKEE_CASE_CHARCOAL:
            shell_lower   = (Color){36, 38, 44, 255};
            shell_main    = (Color){56, 59, 66, 255};
            shell_hi      = (Color){88, 92, 102, 200};
            shell_contour = (Color){24, 26, 30, 220};
            shell_bezel   = (Color){42, 45, 51, 255};
            break;
        case MARKEE_CASE_ORANGE:
            shell_lower   = (Color){178, 70, 20, 255};
            shell_main    = (Color){236, 104, 36, 255};
            shell_hi      = (Color){252, 152, 92, 200};
            shell_contour = (Color){132, 50, 14, 220};
            shell_bezel   = (Color){192, 80, 26, 255};
            break;
        case MARKEE_CASE_RETRO:
            shell_lower   = (Color){158, 148, 128, 255};
            shell_main    = (Color){216, 206, 184, 255};
            shell_hi      = (Color){238, 230, 212, 200};
            shell_contour = (Color){122, 114, 98, 220};
            shell_bezel   = (Color){172, 162, 140, 255};
            break;
        case MARKEE_CASE_WHITE:
        default:
            shell_lower   = (Color){168, 164, 156, 255};
            shell_main    = (Color){230, 227, 220, 255};
            shell_hi      = (Color){248, 246, 242, 200};
            shell_contour = (Color){132, 129, 122, 220};
            shell_bezel   = (Color){180, 176, 168, 255};
            break;
    }

    Rectangle body = {L->body_x, L->body_y, L->body_w, L->body_h};
    Rectangle body_lower = {L->body_x, L->body_y + 2.0f * z, L->body_w, L->body_h};
    DrawRectangleRounded(body_lower, body_r, 16, shell_lower);

    /* Main molded plastic shell */
    DrawRectangleRounded(body, body_r, 16, shell_main);

    /* Top specular molded highlight rim */
    Rectangle body_hi = {L->body_x + 1.5f * z, L->body_y + 1.5f * z,
                         L->body_w - 3.0f * z, L->body_h - 3.5f * z};
    DrawRectangleRoundedLinesEx(body_hi, body_hi_r, 16, fmaxf(1.0f, 1.5f * z), shell_hi);

    /* Outer subtle contour line */
    DrawRectangleRoundedLinesEx(body, body_r, 16, fmaxf(1.0f, 1.2f * z), shell_contour);

    /* 4. Inset black polycarbonate front faceplate with recessed bezel */
    float bpad = 2.0f * z;
    Rectangle bezel_outer = {
        L->face_x - bpad, L->face_y - bpad,
        L->face_w + bpad * 2.0f, L->face_h + bpad * 2.0f
    };
    DrawRectangleRounded(bezel_outer, bezel_r, 14, shell_bezel);

    Rectangle face = {L->face_x, L->face_y, L->face_w, L->face_h};
    DrawRectangleRounded(face, face_r, 14, (Color){18, 19, 23, 255});

    /* Subtle inner chamfer rim around the smoked polycarbonate panel */
    DrawRectangleRoundedLinesEx(face, face_r, 14, fmaxf(1.0f, 1.5f * z), (Color){44, 47, 54, 255});

    /* Deep black recessed LED cavity */
    float cavity_pad = fmaxf(3.0f * z, L->cell_pitch * 0.45f);
    Rectangle cavity = {
        L->matrix_x - cavity_pad,
        L->matrix_y - cavity_pad,
        L->matrix_w + cavity_pad * 2.0f,
        L->matrix_h + cavity_pad * 2.0f
    };
    float ref_cavity_h = L->cell_pitch * (float)MARKEE_DEFAULT_HEIGHT + cavity_pad * 2.0f;
    float cavity_r = scale_roundness(0.08f, ref_cavity_h, cavity.width, cavity.height);
    DrawRectangleRounded(cavity, cavity_r, 8, (Color){8, 9, 11, 255});
    DrawRectangleRoundedLinesEx(cavity, cavity_r, 8, fmaxf(1.0f, 1.0f * z), (Color){28, 30, 36, 255});

    /* 5. WxH LED Matrix rendering */
    MatrixPaint paint = {L, pixels, bright, cavity, cavity_r};
    switch (L->pixel_shape) {
        case MARKEE_PIXEL_SMD: draw_smd(&paint); break;
        case MARKEE_PIXEL_BULB: draw_bulb(&paint); break;
        case MARKEE_PIXEL_LCD: draw_lcd(&paint); break;
        case MARKEE_PIXEL_VFD: draw_vfd(&paint); break;
        case MARKEE_PIXEL_INCANDESCENT: draw_incandescent(&paint); break;
        case MARKEE_PIXEL_PLASMA: draw_plasma(&paint); break;
        case MARKEE_PIXEL_CRT: draw_crt(&paint); break;
        case MARKEE_PIXEL_FLIPDOT: draw_flipdot(&paint); break;
        default: draw_leds(&paint); break;
    }

    /* 6. Subtle smoked polycarbonate top-surface sheen */
    Rectangle sheen = {L->face_x + 4.0f * z, L->face_y + 2.0f * z,
                       L->face_w - 8.0f * z, L->face_h * 0.28f};
    DrawRectangleGradientV((int)sheen.x, (int)sheen.y, (int)sheen.width, (int)sheen.height,
                           (Color){255, 255, 255, 13}, (Color){255, 255, 255, 0});
}
