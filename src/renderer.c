#define _POSIX_C_SOURCE 200809L

#include "renderer.h"

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "canvas_soft.h"
#include "platform_win.h"
#include "wlayer.h"

#define MARKEE_PI 3.14159265358979323846f

static bool point_in_rect(MkVec2 p, MkRect r) {
    return p.x >= r.x && p.x <= r.x + r.w && p.y >= r.y && p.y <= r.y + r.h;
}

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

float renderer_detect_dpi(int monitor_w, int monitor_phys_w_mm) {
    if (monitor_w <= 0 || monitor_phys_w_mm <= 0) return 0.0f;
    float detected = (float)monitor_w / ((float)monitor_phys_w_mm / MARKEE_MM_PER_INCH);
    return (detected >= MARKEE_MIN_VALID_DPI && detected <= MARKEE_MAX_VALID_DPI) ? detected : 0.0f;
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
    float detected = renderer_detect_dpi(monitor_w, monitor_phys_w_mm);
    if (override_dpi > 0.0f) {
        dpi = override_dpi;
    } else if (detected > 0.0f) {
        dpi = detected;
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
static MkOffscreenTarget *g_layer_rt = NULL;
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

/* Which edges a --position/--corner hugs: -1 left/top, 0 centered, +1 right/bottom. */
static void position_align(const MarkeeWindowOpts *opts, int *h, int *v) {
    *h = 0;
    *v = 0;
    if (opts->has_position) {
        if (!opts->center_x) *h = (opts->from_right || opts->pos_x < 0) ? 1 : -1;
        if (!opts->center_y) *v = (opts->from_bottom || opts->pos_y < 0) ? 1 : -1;
        return;
    }
    switch (opts->corner) {
        case MARKEE_CORNER_TOP_LEFT: *h = -1; *v = -1; break;
        case MARKEE_CORNER_TOP_RIGHT: *h = 1; *v = -1; break;
        case MARKEE_CORNER_BOTTOM_LEFT: *h = -1; *v = 1; break;
        case MARKEE_CORNER_BOTTOM_RIGHT: *h = 1; *v = 1; break;
        case MARKEE_CORNER_TOP: *v = -1; break;
        case MARKEE_CORNER_BOTTOM: *v = 1; break;
        case MARKEE_CORNER_LEFT: *h = -1; break;
        case MARKEE_CORNER_RIGHT: *h = 1; break;
        case MARKEE_CORNER_CENTER: default: break;
    }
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

    position_align(opts, &h, &v);
    if (opts->has_position) {
        if (h != 0) h_off = h > 0 ? -opts->pos_x : opts->pos_x;
        if (v != 0) v_off = v > 0 ? -opts->pos_y : opts->pos_y;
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
    if (g_layer_rt) mk_win_offscreen_destroy(g_layer_rt);
    g_layer_rt = mk_win_offscreen_create(lw * g_layer_scale, lh * g_layer_scale);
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

    /* The current offscreen backend still needs a hidden context window, never mapped. */
    mk_win_init(64, 64, title, MK_WIN_FLAG_HIDDEN, MARKEE_REFRESH_HZ);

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

/* Where the case sits when the window is bigger than asked for: from --position/--corner. */
static int g_win_align_h = 0, g_win_align_v = 0;

/* The compositor can size the window itself (e.g. Hyprland fullscreen): place the case in
 * whatever size we got, aligned like --position (keeping its usual margin on the anchored
 * edge), and go back to the computed layout when the window returns to it. */
static void fit_layout_to_window(MarkeeLayout *L) {
    int aw = 0, ah = 0;
    mk_win_get_size(&aw, &ah);
    if (aw <= 0 || ah <= 0 || (aw == L->window_w && ah == L->window_h)) return;
    /* Our own resize/drag sets the size asynchronously; don't chase a stale size mid-gesture. */
    if (mk_win_mouse_down(MK_MOUSE_LEFT)) return;
    MarkeeLayout next = renderer_compute_layout(L->width, L->height, L->zoom,
                                                L->pixel_shape, L->dpi, 0, 0);
    next.borderless = L->borderless;
    next.case_theme = L->case_theme;
    renderer_apply_borderless_margins(&next);
    if (aw != next.window_w || ah != next.window_h) {
        /* Left/top keep the natural margin (dx/dy 0); right/bottom keep it on the far edge. */
        float dx = g_win_align_h < 0 ? 0.0f
                 : g_win_align_h > 0 ? (float)(aw - next.window_w)
                 : roundf(((float)aw - next.body_w) * 0.5f - next.body_x);
        float dy = g_win_align_v < 0 ? 0.0f
                 : g_win_align_v > 0 ? (float)(ah - next.window_h)
                 : roundf(((float)ah - next.body_h) * 0.5f - next.body_y);
        next.window_w = aw;
        next.window_h = ah;
        next.body_x += dx;
        next.body_y += dy;
        next.face_x += dx;
        next.face_y += dy;
        next.matrix_x += dx;
        next.matrix_y += dy;
    }
    *L = next;
}

bool renderer_frame_begin(MarkeeLayout *L) {
    if (!g_layer) {
        if (L) fit_layout_to_window(L);
        return !mk_win_should_close();
    }
    if (!wlayer_dispatch(g_layer)) return false;
    if (wlayer_key_pressed(g_layer, MK_KEY_ESCAPE)) return false;  /* exit key, as in a window */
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

static uint64_t hash_u32(uint64_t h, uint32_t v) {
    h = (h ^ (v & 0xffu)) * 1099511628211ULL;
    h = (h ^ ((v >> 8) & 0xffu)) * 1099511628211ULL;
    h = (h ^ ((v >> 16) & 0xffu)) * 1099511628211ULL;
    h = (h ^ ((v >> 24) & 0xffu)) * 1099511628211ULL;
    return h;
}

static uint64_t hash_f32(uint64_t h, float f) {
    uint32_t bits = 0;
    memcpy(&bits, &f, sizeof(bits));
    return hash_u32(h, bits);
}

static uint64_t hash_frame_state(const MarkeeLayout *L, const uint8_t *pixels, uint8_t brightness) {
    uint64_t h = 14695981039346656037ULL;
    h = hash_u32(h, (uint32_t)L->width);
    h = hash_u32(h, (uint32_t)L->height);
    h = hash_f32(h, L->zoom);
    h = hash_u32(h, (uint32_t)L->pixel_shape);
    h = hash_u32(h, (uint32_t)L->case_theme);
    h = hash_u32(h, L->borderless ? 1u : 0u);
    h = hash_u32(h, (uint32_t)L->window_w);
    h = hash_u32(h, (uint32_t)L->window_h);
    h = hash_f32(h, L->dpi);
    h = hash_f32(h, L->body_x);
    h = hash_f32(h, L->body_y);
    h = (h ^ (uint64_t)brightness) * 1099511628211ULL;
    h = (h ^ (uint64_t)(g_system_dark_mode ? 1 : 0)) * 1099511628211ULL;
    size_t n = (size_t)L->width * (size_t)L->height * 3;
    for (size_t i = 0; i < n; i++) {
        h = (h ^ pixels[i]) * 1099511628211ULL;
    }
    return h;
}

static bool style_animates_continuously(MarkeePixelShape shape) {
    return shape == MARKEE_PIXEL_INCANDESCENT ||
           shape == MARKEE_PIXEL_PLASMA ||
           shape == MARKEE_PIXEL_FLIPDOT;
}

static bool g_retained_valid = false;
static uint64_t g_retained_hash = 0;

void renderer_frame_draw(const MarkeeLayout *L, const uint8_t *pixels, uint8_t brightness) {
    if (g_layer && g_layer_rt) {
        mk_win_begin_frame();
        const MkCanvas *canvas = mk_win_offscreen_begin(g_layer_rt);
        if (canvas) {
            renderer_draw_canvas(canvas, L, pixels, brightness, mk_win_get_frame_time(), mk_win_get_time());
            int w = 0, h = 0;
            bool bottom_up = true;
            uint8_t *px = mk_win_offscreen_end_readback(g_layer_rt, &w, &h, &bottom_up);
            if (px) {
                wlayer_present(g_layer, px, w, h, bottom_up);
                mk_win_offscreen_free_pixels(px);
            }
        }
        mk_win_end_frame();
        return;
    }

    bool surface_dirty = mk_win_take_surface_dirty();
    if (mk_win_retains_frame() && L && pixels && !style_animates_continuously(L->pixel_shape)) {
        uint64_t h = hash_frame_state(L, pixels, brightness);
        if (g_retained_valid && !surface_dirty && h == g_retained_hash) {
            /* Surface still holds an identical frame; pace and pump OS events without redrawing. */
            mk_win_end_frame();
            return;
        }
        g_retained_hash = h;
        g_retained_valid = true;
    } else {
        g_retained_valid = false;
    }

    mk_win_begin_frame();
    renderer_draw(L, pixels, brightness);
    mk_win_end_frame();
}

void renderer_close_window(void) {
    g_retained_valid = false;
    g_retained_hash = 0;
    if (g_layer) {
        if (g_layer_rt) {
            mk_win_offscreen_destroy(g_layer_rt);
            g_layer_rt = NULL;
        }
        wlayer_destroy(g_layer);
        g_layer = NULL;
    }
    mk_win_close();
}

/* Pointer input from the platform window, or from the layer surface (scaled to buffer pixels). */
static MkVec2 in_mouse(void) {
    if (g_layer) {
        float x = -1.0f, y = -1.0f;
        wlayer_pointer(g_layer, &x, &y);
        return (MkVec2){x * (float)g_layer_scale, y * (float)g_layer_scale};
    }
    return mk_win_mouse_pos();
}
static bool in_pressed(int b) { return g_layer ? wlayer_button_pressed(g_layer, b) : mk_win_mouse_pressed(b); }
static bool in_released(int b) { return g_layer ? wlayer_button_released(g_layer, b) : mk_win_mouse_released(b); }
bool renderer_key_pressed(int key) { return g_layer ? wlayer_key_pressed(g_layer, key) : mk_win_key_pressed(key); }
bool renderer_key_down(int key) { return g_layer ? wlayer_key_down(g_layer, key) : mk_win_key_down(key); }
static MkVec2 in_window_pos(void) { return g_layer ? (MkVec2){0.0f, 0.0f} : mk_win_get_position(); }

MarkeeLayout renderer_init_window_ex(int width, int height, float zoom,
                                     MarkeePixelShape pixel_shape,
                                     const char *host, uint16_t port,
                                     float override_dpi,
                                     const MarkeeWindowOpts *opts) {
    MarkeeWindowOpts def = {0};
    if (!opts) opts = &def;

    if (opts->layer_shell != MARKEE_LAYER_OFF) {
        char ltitle[160];
        snprintf(ltitle, sizeof(ltitle), "markee — %dx%d LED Display", width, height);
        MarkeeLayout layered;
        if (layer_init(width, height, zoom, pixel_shape, override_dpi, opts, ltitle, &layered)) return layered;
    }
    position_align(opts, &g_win_align_h, &g_win_align_v);
    unsigned int flags = MK_WIN_FLAG_HIGHDPI | MK_WIN_FLAG_MSAA_4X;
    if (opts->always_on_top) {
        flags |= MK_WIN_FLAG_TOPMOST;
    }
    if (opts->borderless) {
        flags |= MK_WIN_FLAG_BORDERLESS;
    }

    /* Initial window using fallback DPI so the platform initializes monitor metrics cleanly */
    MarkeeLayout initial = renderer_compute_layout(width, height, zoom, pixel_shape, override_dpi, 0, 0);
    initial.borderless = opts->borderless;
    renderer_apply_borderless_margins(&initial);

    char title[160];
    snprintf(title, sizeof(title), "markee — %dx%d LED Display (http://%s:%u)",
             width, height, host ? host : MARKEE_DEFAULT_HOST, (unsigned)port);

    mk_win_init(initial.window_w, initial.window_h, title, flags, MARKEE_REFRESH_HZ);

    int mon_w = 0, mon_h = 0, phys_w_mm = 0;
    mk_win_get_monitor_info(&mon_w, &mon_h, &phys_w_mm);

    MarkeeLayout layout = renderer_compute_layout(width, height, zoom, pixel_shape, override_dpi, mon_w, phys_w_mm);
    layout.borderless = opts->borderless;
    layout.case_theme = opts->case_theme;
    renderer_apply_borderless_margins(&layout);
    if (layout.window_w != initial.window_w || layout.window_h != initial.window_h) {
        mk_win_set_size(layout.window_w, layout.window_h);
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
        mk_win_set_position(px, py);
    }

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
    mk_win_set_topmost(enabled);
}

bool renderer_set_zoom(MarkeeLayout *L, float new_zoom) {
    if (!L || g_layer) return false;
    float z = roundf(new_zoom * 100.0f) / 100.0f;
    if (z < MARKEE_MIN_ZOOM) z = MARKEE_MIN_ZOOM;
    if (z > MARKEE_MAX_ZOOM) z = MARKEE_MAX_ZOOM;
    if (fabsf(z - L->zoom) < 0.005f) return false;

    MkVec2 wp = mk_win_get_position();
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
        mk_win_set_size(next.window_w, next.window_h);
    }
    if (nx != (int)roundf(wp.x) || ny != (int)roundf(wp.y)) {
        mk_win_set_position(nx, ny);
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

static ResizeCorner hit_resize_corner(const MarkeeLayout *L, MkVec2 mp) {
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
    static int cur_cursor = MK_CURSOR_DEFAULT;

    if (out_finished) *out_finished = false;
    if (!L || g_layer) {  /* a layer surface is placed by anchors and has no resize handles */
        active = RESIZE_NONE;
        return false;
    }

    MkVec2 mp = mk_win_mouse_pos();
    ResizeCorner corner = (active != RESIZE_NONE) ? active : hit_resize_corner(L, mp);
    int want_cursor = MK_CURSOR_DEFAULT;
    if (corner == RESIZE_TL || corner == RESIZE_BR) {
        want_cursor = MK_CURSOR_RESIZE_NWSE;
    } else if (corner == RESIZE_TR || corner == RESIZE_BL) {
        want_cursor = MK_CURSOR_RESIZE_NESW;
    }
    if (want_cursor != cur_cursor) {
        mk_win_set_cursor(want_cursor);
        cur_cursor = want_cursor;
    }

    if (active == RESIZE_NONE && mk_win_mouse_pressed(MK_MOUSE_LEFT) && corner != RESIZE_NONE) {
        MkVec2 wp = mk_win_get_position();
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
        if (mk_win_mouse_down(MK_MOUSE_LEFT)) {
            MkVec2 wp = mk_win_get_position();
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
                    mk_win_set_size(next.window_w, next.window_h);
                }
                if (nx != (int)roundf(wp.x) || ny != (int)roundf(wp.y)) {
                    mk_win_set_position(nx, ny);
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
    static MkVec2 grab_offset = {0.0f, 0.0f};

    if (!L || !L->borderless || g_layer) {
        dragging = false;
        g_borderless_drag_moved = false;
        return false;
    }

    if (mk_win_mouse_pressed(MK_MOUSE_LEFT)) {
        g_borderless_drag_moved = false;
        MkVec2 mp = mk_win_mouse_pos();
        MkRect body = {L->body_x, L->body_y, L->body_w, L->body_h};
        if (point_in_rect(mp, body)) {
            dragging = true;
            grab_offset = mp;
        }
    }

    if (dragging) {
        if (mk_win_mouse_down(MK_MOUSE_LEFT)) {
            MkVec2 wp = mk_win_get_position();
            MkVec2 mp = mk_win_mouse_pos();
            int nx = (int)roundf(wp.x + mp.x - grab_offset.x);
            int ny = (int)roundf(wp.y + mp.y - grab_offset.y);
            if (nx != (int)roundf(wp.x) || ny != (int)roundf(wp.y)) {
                mk_win_set_position(nx, ny);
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
    static MkVec2 left_start = {0.0f, 0.0f};
    static bool right_down = false;
    static MkVec2 right_start = {0.0f, 0.0f};

    if (out_x) *out_x = -1;
    if (out_y) *out_y = -1;
    if (out_btn) *out_btn = "";
    if (!L) return 0;

    MkVec2 wp = in_window_pos();
    if (in_pressed(MK_MOUSE_LEFT)) {
        left_down = true;
        MkVec2 p = in_mouse();
        left_start = (MkVec2){wp.x + p.x, wp.y + p.y};
    }
    if (in_pressed(MK_MOUSE_RIGHT)) {
        right_down = true;
        MkVec2 p = in_mouse();
        right_start = (MkVec2){wp.x + p.x, wp.y + p.y};
    }

    bool clicked = false;
    MkVec2 mp = {0.0f, 0.0f};
    const char *btn = "left";

    if (left_down && in_released(MK_MOUSE_LEFT)) {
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
    } else if (right_down && in_released(MK_MOUSE_RIGHT)) {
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

    MkRect matrix = {L->matrix_x, L->matrix_y, L->matrix_w, L->matrix_h};
    if (point_in_rect(mp, matrix) && L->cell_pitch > 0.0f) {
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

    MkRect body = {L->body_x, L->body_y, L->body_w, L->body_h};
    if (point_in_rect(mp, body)) {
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

/* What each pixel-style painter gets: the canvas, layout, frame, timing, and recessed cavity. */
typedef struct {
    const MkCanvas *C;
    const MarkeeLayout *L;
    const uint8_t *pixels;
    float bright; /* 0..1 */
    uint8_t bright_lut[256];
    float dt;     /* < 0: still snapshot; animated styles show their settled state and keep their state */
    double now;
    MkRect cavity;
    float cavity_r;
} MatrixPaint;

/* square and circle: LED dies behind a smoked diffuser */
static void draw_leds(const MatrixPaint *p) {
    const MkCanvas *C = p->C;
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
    const MkColor unlit = {20, 22, 26, 255};
    for (int y = 0; y < h; y++) {
        float cell_y = L->matrix_y + (float)y * pitch;
        float cy = cell_y + pitch * 0.5f;
        float py = cell_y + led_inset;
        for (int x = 0; x < w; x++) {
            float cell_x = L->matrix_x + (float)x * pitch;
            if (is_circle) {
                C->fill_circle(C->ctx, cell_x + pitch * 0.5f, cy, circle_r, unlit);
            } else if (detailed) {
                C->fill_rounded_rect(C->ctx, (MkRect){cell_x + led_inset, py, led_size, led_size}, 0.28f, 4, unlit);
            } else {
                C->fill_rect(C->ctx, (MkRect){cell_x + led_inset, py, fmaxf(1.0f, led_size), fmaxf(1.0f, led_size)}, unlit);
            }
        }
    }

    /* Pass B: Soft polycarbonate diffuser halos for lit pixels */
    if (bright > 0.0f && detailed) {
        const uint8_t *lut = p->bright_lut;
        for (int y = 0; y < h; y++) {
            float cy = L->matrix_y + ((float)y + 0.5f) * pitch;
            const uint8_t *row = pixels + (size_t)y * (size_t)w * 3;
            for (int x = 0; x < w; x++) {
                uint8_t r = lut[row[0]];
                uint8_t g = lut[row[1]];
                uint8_t b = lut[row[2]];
                row += 3;

                int maxc = r > g ? (r > b ? r : b) : (g > b ? g : b);
                if (maxc < 10) continue;

                float cx = L->matrix_x + ((float)x + 0.5f) * pitch;
                uint8_t halo_alpha = (uint8_t)(18 + (maxc * 52) / 255);
                C->fill_circle(C->ctx, cx, cy, pitch * 0.88f, (MkColor){r, g, b, halo_alpha});
            }
        }
    }

    /* Pass C: Illuminated LED dies */
    if (bright > 0.0f) {
        const uint8_t *lut = p->bright_lut;
        for (int y = 0; y < h; y++) {
            float cell_y = L->matrix_y + (float)y * pitch;
            float cy = cell_y + pitch * 0.5f;
            const uint8_t *row = pixels + (size_t)y * (size_t)w * 3;
            for (int x = 0; x < w; x++) {
                uint8_t r = lut[row[0]];
                uint8_t g = lut[row[1]];
                uint8_t b = lut[row[2]];
                row += 3;

                if ((r | g | b) == 0) continue;

                float cell_x = L->matrix_x + (float)x * pitch;

                MkColor led_col = {
                    clamp_u8(r + (20 * (255 - r)) / 2550),
                    clamp_u8(g + (22 * (255 - g)) / 2550),
                    clamp_u8(b + (26 * (255 - b)) / 2550),
                    255
                };

                if (is_circle) {
                    float cx = cell_x + pitch * 0.5f;
                    C->fill_circle(C->ctx, cx, cy, circle_r, led_col);

                    if (detailed) {
                        int lum = (r * 3 + g * 6 + b) / 10;
                        if (lum > 70) {
                            int boost = (lum - 70) / 5;
                            MkColor core_col = {
                                clamp_u8(r + boost),
                                clamp_u8(g + boost),
                                clamp_u8(b + boost),
                                160
                            };
                            C->fill_circle(C->ctx, cx, cy, circle_core_r, core_col);
                        }
                    }
                } else if (detailed) {
                    C->fill_rounded_rect(
                        C->ctx,
                        (MkRect){cell_x + led_inset, cell_y + led_inset, led_size, led_size},
                        0.28f, 4, led_col);

                    int lum = (r * 3 + g * 6 + b) / 10;
                    if (lum > 70) {
                        int boost = (lum - 70) / 5;
                        MkColor core_col = {
                            clamp_u8(r + boost),
                            clamp_u8(g + boost),
                            clamp_u8(b + boost),
                            160
                        };
                        C->fill_rounded_rect(
                            C->ctx,
                            (MkRect){cell_x + core_inset, cell_y + core_inset, core_size, core_size},
                            0.45f, 4, core_col);
                    }
                } else {
                    C->fill_rect(
                        C->ctx,
                        (MkRect){cell_x + led_inset, cell_y + led_inset,
                                 fmaxf(1.0f, led_size), fmaxf(1.0f, led_size)},
                        led_col);
                }
            }
        }
    }
}

/* Pixel (x, y) scaled by the brightness setting. */
static inline void lit_rgb(const MatrixPaint *p, int x, int y, uint8_t *r, uint8_t *g, uint8_t *b) {
    size_t idx = ((size_t)y * (size_t)p->L->width + (size_t)x) * 3;
    *r = p->bright_lut[p->pixels[idx + 0]];
    *g = p->bright_lut[p->pixels[idx + 1]];
    *b = p->bright_lut[p->pixels[idx + 2]];
}

/* smd: bare 3-in-1 SMD chips on a black LED-wall tile; no diffuser, so no glow */
static void draw_smd(const MatrixPaint *p) {
    const MkCanvas *C = p->C;
    const MarkeeLayout *L = p->L;
    const float pitch = L->cell_pitch;
    const float chip = fmaxf(1.0f, pitch * 0.56f);
    const float inset = (pitch - chip) * 0.5f;
    const float edge = fmaxf(1.0f, pitch * 0.06f);

    C->fill_rounded_rect(C->ctx, p->cavity, p->cavity_r, 8, (MkColor){4, 4, 5, 255});
    /* Pass 0: chip fills (contiguous flat rects); Pass 1: package edges (non-overlapping cells). */
    for (int y = 0; y < L->height; y++) {
        float cy = L->matrix_y + (float)y * pitch + inset;
        for (int x = 0; x < L->width; x++) {
            MkRect c = {L->matrix_x + (float)x * pitch + inset, cy, chip, chip};
            uint8_t r, g, b;
            lit_rgb(p, x, y, &r, &g, &b);
            if ((r | g | b) == 0) {
                C->fill_rect(C->ctx, c, (MkColor){26, 26, 28, 255});
            } else {
                C->fill_rect(C->ctx, c, (MkColor){r, g, b, 255});
            }
        }
    }
    if (pitch >= 6.0f) {
        for (int y = 0; y < L->height; y++) {
            float cy = L->matrix_y + (float)y * pitch + inset;
            for (int x = 0; x < L->width; x++) {
                uint8_t r, g, b;
                lit_rgb(p, x, y, &r, &g, &b);
                if ((r | g | b) == 0) continue;
                MkRect c = {L->matrix_x + (float)x * pitch + inset, cy, chip, chip};
                C->stroke_rect(C->ctx, c, edge, (MkColor){0, 0, 0, 90}); /* package edge */
            }
        }
    }
}

/* bulb: big diffused round LEDs, like a marquee sign: a milky lens and a wide glow */
static void draw_bulb(const MatrixPaint *p) {
    const MkCanvas *C = p->C;
    const MarkeeLayout *L = p->L;
    const float pitch = L->cell_pitch;
    const float lens_r = fmaxf(0.5f, pitch * 0.44f);
    const bool detailed = (pitch >= 3.0f);

    /* Pass 0: glows; Pass 1: lenses & hot cores (all contiguous circles); Pass 2: unlit lens rims. */
    if (detailed) {
        for (int y = 0; y < L->height; y++) {
            float cy = L->matrix_y + ((float)y + 0.5f) * pitch;
            for (int x = 0; x < L->width; x++) {
                uint8_t r, g, b;
                lit_rgb(p, x, y, &r, &g, &b);
                int maxc = r > g ? (r > b ? r : b) : (g > b ? g : b);
                if (maxc >= 10) {
                    float cx = L->matrix_x + ((float)x + 0.5f) * pitch;
                    C->fill_circle(C->ctx, cx, cy, pitch * 1.25f,
                                   (MkColor){r, g, b, (uint8_t)(24 + maxc * 56 / 255)});
                }
            }
        }
    }
    bool any_unlit = false;
    for (int y = 0; y < L->height; y++) {
        float cy = L->matrix_y + ((float)y + 0.5f) * pitch;
        for (int x = 0; x < L->width; x++) {
            float cx = L->matrix_x + ((float)x + 0.5f) * pitch;
            uint8_t r, g, b;
            lit_rgb(p, x, y, &r, &g, &b);
            int maxc = r > g ? (r > b ? r : b) : (g > b ? g : b);
            if (maxc == 0) {
                C->fill_circle(C->ctx, cx, cy, lens_r, (MkColor){34, 32, 30, 255});
                any_unlit = true;
                continue;
            }
            /* the milky lens scatters some white into the colour */
            int milk = maxc * 38 / 255;
            C->fill_circle(C->ctx, cx, cy, lens_r,
                           (MkColor){clamp_u8(r + milk), clamp_u8(g + milk), clamp_u8(b + milk), 255});
            if (detailed) {
                int hot = maxc * 110 / 255;
                C->fill_circle(C->ctx, cx, cy, lens_r * 0.5f,
                               (MkColor){clamp_u8(r + hot), clamp_u8(g + hot), clamp_u8(b + hot), 200});
            }
        }
    }
    if (detailed && any_unlit) {
        for (int y = 0; y < L->height; y++) {
            float cy = L->matrix_y + ((float)y + 0.5f) * pitch;
            for (int x = 0; x < L->width; x++) {
                uint8_t r, g, b;
                lit_rgb(p, x, y, &r, &g, &b);
                if ((r | g | b) == 0) {
                    float cx = L->matrix_x + ((float)x + 0.5f) * pitch;
                    C->stroke_circle(C->ctx, cx, cy, lens_r, (MkColor){54, 52, 48, 255});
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
    const MkCanvas *C = p->C;
    const MarkeeLayout *L = p->L;
    const float pitch = L->cell_pitch;
    const float seg = fmaxf(1.0f, pitch * 0.9f);
    const float inset = (pitch - seg) * 0.5f;
    const float shadow = pitch * 0.12f;
    const float k = 0.25f + 0.75f * p->bright;

    C->fill_rounded_rect(C->ctx, p->cavity, p->cavity_r, 8,
                         (MkColor){(uint8_t)(150 * k), (uint8_t)(168 * k), (uint8_t)(120 * k), 255});
    for (int pass = 0; pass < 2; pass++) { /* 0: shadows, 1: segments */
        for (int y = 0; y < L->height; y++) {
            for (int x = 0; x < L->width; x++) {
                const uint8_t *px = &p->pixels[((size_t)y * (size_t)L->width + (size_t)x) * 3];
                int lum = luma(px[0], px[1], px[2]);
                MkRect c = {L->matrix_x + (float)x * pitch + inset, L->matrix_y + (float)y * pitch + inset, seg, seg};
                if (pass == 0) {
                    if (lum > 0) {
                        c.x += shadow;
                        c.y += shadow;
                        C->fill_rect(C->ctx, c, (MkColor){0, 0, 0, (uint8_t)(lum * 50 / 255)});
                    }
                    continue;
                }
                /* off segments stay faintly visible, as on a real panel */
                C->fill_rect(C->ctx, c, (MkColor){38, 46, 30, (uint8_t)(12 + lum * 218 / 255)});
            }
        }
    }
}

/* vfd: a vacuum-fluorescent dot matrix: teal-cyan phosphor dots glowing behind a fine wire mesh;
 * colour is ignored (luma only), as a VFD has a single phosphor */
static void draw_vfd(const MatrixPaint *p) {
    const MkCanvas *C = p->C;
    const MarkeeLayout *L = p->L;
    const float pitch = L->cell_pitch;
    const float dot = fmaxf(1.0f, pitch * 0.66f);
    const float inset = (pitch - dot) * 0.5f;
    const bool detailed = (pitch >= 4.0f);

    static float vfd_sqrt_lut[256];
    static bool vfd_lut_ready = false;
    if (!vfd_lut_ready) {
        for (int i = 0; i < 256; i++) {
            vfd_sqrt_lut[i] = 0.1f + 0.9f * sqrtf((float)i / 255.0f);
        }
        vfd_lut_ready = true;
    }

    C->fill_rounded_rect(C->ctx, p->cavity, p->cavity_r, 8, (MkColor){6, 14, 14, 255});
    for (int pass = 0; pass < 2; pass++) { /* 0: glows, 1: dots */
        for (int y = 0; y < L->height; y++) {
            for (int x = 0; x < L->width; x++) {
                uint8_t r, g, b;
                lit_rgb(p, x, y, &r, &g, &b);
                int lum = luma(r, g, b);
                float cx = L->matrix_x + (float)x * pitch, cy = L->matrix_y + (float)y * pitch;
                if (pass == 0) {
                    if (detailed && lum >= 10) {
                        C->fill_circle(C->ctx, cx + pitch * 0.5f, cy + pitch * 0.5f, pitch * 0.8f,
                                       (MkColor){60, 255, 210, (uint8_t)(10 + lum * 45 / 255)});
                    }
                    continue;
                }
                MkRect c = {cx + inset, cy + inset, dot, dot};
                if (lum == 0) {
                    C->fill_rounded_rect(C->ctx, c, 0.3f, 4, (MkColor){14, 32, 30, 255});
                    continue;
                }
                float k = vfd_sqrt_lut[lum]; /* phosphor is bright even when driven low */
                C->fill_rounded_rect(C->ctx, c, 0.3f, 4,
                                     (MkColor){(uint8_t)(60 * k), (uint8_t)(255 * k), (uint8_t)(210 * k), 255});
                if (detailed && lum > 140) { /* hot phosphor saturates toward white */
                    uint8_t a = (uint8_t)((lum - 140) * 120 / 115);
                    float core = dot * 0.5f;
                    C->fill_rounded_rect(C->ctx,
                                         (MkRect){c.x + (dot - core) * 0.5f, c.y + (dot - core) * 0.5f, core, core},
                                         0.4f, 4, (MkColor){220, 255, 245, a});
                }
            }
        }
    }
    /* the control-grid mesh sits in front of the phosphor, two wires per cell */
    if (detailed) {
        const float t = fmaxf(1.0f, pitch * 0.05f);
        const MkColor wire = {0, 0, 0, 34};
        for (int i = 0; i <= L->width * 2; i++) {
            float x = L->matrix_x + (float)i * pitch * 0.5f;
            C->draw_line(C->ctx, x, L->matrix_y, x, L->matrix_y + L->matrix_h, t, wire);
        }
        for (int i = 0; i <= L->height * 2; i++) {
            float y = L->matrix_y + (float)i * pitch * 0.5f;
            C->draw_line(C->ctx, L->matrix_x, y, L->matrix_x + L->matrix_w, y, t, wire);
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
    const MkCanvas *C = p->C;
    const MarkeeLayout *L = p->L;
    const float pitch = L->cell_pitch;
    const bool detailed = (pitch >= 3.0f);
    const size_t n = (size_t)L->width * (size_t)L->height * 3;
    float *h = anim_buffer(&heat, &heat_len, n);
    if (!h) {
        draw_leds(p);
        return;
    }
    const float dt = fminf(p->dt, 0.1f);
    const float k_rise = dt > 0.0f ? (1.0f - expf(-dt / 0.05f)) : 0.0f;
    const float k_fall = dt > 0.0f ? (1.0f - expf(-dt / 0.18f)) : 0.0f;

    for (int pass = 0; pass < 4; pass++) { /* 0: sockets, 1: glows + heat, 2: bulbs, 3: filaments */
        if (pass == 3 && !detailed) break;
        for (int y = 0; y < L->height; y++) {
            float cy = L->matrix_y + ((float)y + 0.5f) * pitch;
            for (int x = 0; x < L->width; x++) {
                float cx = L->matrix_x + ((float)x + 0.5f) * pitch;
                if (pass == 0) {
                    C->fill_circle(C->ctx, cx, cy, pitch * 0.45f, (MkColor){44, 42, 40, 255});
                    C->fill_circle(C->ctx, cx, cy, pitch * 0.37f, (MkColor){20, 19, 18, 255});
                    continue;
                }
                float settled[3];
                float *hp = p->dt < 0.0f ? settled : &h[((size_t)y * (size_t)L->width + (size_t)x) * 3];
                if (hp == settled) {
                    uint8_t r, g, b;
                    lit_rgb(p, x, y, &r, &g, &b);
                    hp[0] = (float)r * (1.0f / 255.0f);
                    hp[1] = (float)g * (1.0f / 255.0f);
                    hp[2] = (float)b * (1.0f / 255.0f);
                } else if (pass == 1) {
                    uint8_t r, g, b;
                    lit_rgb(p, x, y, &r, &g, &b);
                    float tr = (float)r * (1.0f / 255.0f);
                    float tg = (float)g * (1.0f / 255.0f);
                    float tb = (float)b * (1.0f / 255.0f);
                    hp[0] += (tr - hp[0]) * (tr > hp[0] ? k_rise : k_fall);
                    hp[1] += (tg - hp[1]) * (tg > hp[1] ? k_rise : k_fall);
                    hp[2] += (tb - hp[2]) * (tb > hp[2] ? k_rise : k_fall);
                }
                float m = fmaxf(hp[0], fmaxf(hp[1], hp[2]));
                if (m < 0.02f) continue;
                if (pass == 3) {
                    if (m > 0.15f) { /* the glowing filament */
                        uint8_t a = (uint8_t)(255 * m);
                        float fw = pitch * 0.14f;
                        C->draw_line(C->ctx, cx - fw, cy, cx + fw, cy, fmaxf(1.0f, pitch * 0.07f),
                                     (MkColor){255, 246, 220, a});
                    }
                    continue;
                }
                /* warm filter: white comes out as a 2700 K-ish warm white */
                uint8_t r = (uint8_t)(255.0f * hp[0]);
                uint8_t g = (uint8_t)(219.0f * hp[1]);
                uint8_t b = (uint8_t)(158.0f * hp[2]);
                if (pass == 1) {
                    if (detailed) C->fill_circle(C->ctx, cx, cy, pitch * 1.05f, (MkColor){r, g, b, (uint8_t)(20 + 70 * m)});
                    continue;
                }
                C->fill_circle(C->ctx, cx, cy, pitch * 0.34f, (MkColor){r, g, b, 255});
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
    const MkCanvas *C = p->C;
    const MarkeeLayout *L = p->L;
    const float pitch = L->cell_pitch;
    const float cell = fmaxf(1.0f, pitch * 0.74f);
    const float inset = (pitch - cell) * 0.5f;
    const bool detailed = (pitch >= 3.0f);
    const unsigned frame = (unsigned)(p->now * 30.0);

    C->fill_rounded_rect(C->ctx, p->cavity, p->cavity_r, 8, (MkColor){10, 4, 3, 255});
    for (int pass = 0; pass < 2; pass++) { /* 0: glows, 1: cells */
        for (int y = 0; y < L->height; y++) {
            for (int x = 0; x < L->width; x++) {
                uint8_t r, g, b;
                lit_rgb(p, x, y, &r, &g, &b);
                float k = (float)luma(r, g, b) / 255.0f * (0.95f + 0.05f * hash01(x, y, frame));
                float cx = L->matrix_x + (float)x * pitch, cy = L->matrix_y + (float)y * pitch;
                if (pass == 0) {
                    if (detailed && k > 0.04f) {
                        C->fill_circle(C->ctx, cx + pitch * 0.5f, cy + pitch * 0.5f, pitch * 1.15f,
                                       (MkColor){255, 90, 20, (uint8_t)(14 + 70 * k)});
                    }
                    continue;
                }
                MkRect c = {cx + inset, cy + inset, cell, cell};
                if (k <= 0.0f) {
                    C->fill_rounded_rect(C->ctx, c, 0.5f, 4, (MkColor){28, 10, 7, 255});
                    continue;
                }
                float v = 0.12f + 0.88f * sqrtf(k);
                C->fill_rounded_rect(C->ctx, c, 0.5f, 4,
                                     (MkColor){(uint8_t)(255 * v), (uint8_t)(96 * v), (uint8_t)(28 * v), 255});
                if (detailed && k > 0.6f) { /* the hottest gas glows yellow-white at the core */
                    float core = cell * 0.5f;
                    C->fill_rounded_rect(C->ctx,
                                         (MkRect){c.x + (cell - core) * 0.5f, c.y + (cell - core) * 0.5f, core, core},
                                         0.5f, 4, (MkColor){255, 196, 130, (uint8_t)(300 * (k - 0.6f))});
                }
            }
        }
    }
}

/* crt: a colour CRT: each pixel is an RGB aperture-grille triad with a dark scanline gap below it,
 * a soft bloom around bright pixels, and a vignette toward the edges of the glass.
 * shortcut: flat glass and no afterglow; a fragment shader would add barrel distortion and phosphor decay. */
static void draw_crt(const MatrixPaint *p) {
    const MkCanvas *C = p->C;
    const MarkeeLayout *L = p->L;
    const float pitch = L->cell_pitch;
    const float line_h = fmaxf(1.0f, pitch * 0.78f);
    const bool detailed = (pitch >= 3.0f);
    const bool triads = (pitch >= 6.0f);
    const float stripe = pitch / 3.0f;

    C->fill_rounded_rect(C->ctx, p->cavity, p->cavity_r, 8, (MkColor){14, 16, 16, 255});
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
                        C->fill_rect(C->ctx, (MkRect){cx - s, cy - s, pitch + 2 * s, pitch + 2 * s},
                                     (MkColor){r, g, b, (uint8_t)(maxc * 40 / 255)});
                    }
                    continue;
                }
                C->fill_rect(C->ctx, (MkRect){cx, cy, pitch, line_h}, (MkColor){r, g, b, 255});
                if (triads) { /* aperture-grille wires split each pixel into its three phosphor stripes */
                    const float wire = fmaxf(1.0f, pitch * 0.05f);
                    for (int s = 1; s <= 3; s++) {
                        C->fill_rect(C->ctx, (MkRect){cx + (float)s * stripe - wire, cy, wire, line_h},
                                     (MkColor){0, 0, 0, 80});
                    }
                }
            }
        }
    }
    /* vignette: the glass darkens toward its edges */
    MkRect v = p->cavity;
    const MkColor dark = {0, 0, 0, 120};
    int vw = (int)(v.w * 0.12f), vh = (int)(v.h * 0.2f);
    C->fill_gradient_h(C->ctx, (int)v.x, (int)v.y, vw, (int)v.h, dark, MK_COLOR_BLANK);
    C->fill_gradient_h(C->ctx, (int)(v.x + v.w) - vw, (int)v.y, vw, (int)v.h, MK_COLOR_BLANK, dark);
    C->fill_gradient_v(C->ctx, (int)v.x, (int)v.y, (int)v.w, vh, dark, MK_COLOR_BLANK);
    C->fill_gradient_v(C->ctx, (int)v.x, (int)(v.y + v.h) - vh, (int)v.w, vh, MK_COLOR_BLANK, dark);
}

/* flipdot: electromechanical flip discs, fluorescent yellow on one face and black on the other.
 * A pixel brighter than 25% shows yellow; a change flips the disc edge-on and over in ~80 ms.
 * Discs reflect room light rather than glowing, so brightness only dims them, like ambient light. */
static void draw_flipdot(const MatrixPaint *p) {
    static float *face;
    static size_t face_len;
    const MkCanvas *C = p->C;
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
    const float step = fminf(p->dt, 0.1f) / 0.08f;
    const float amb = 0.35f + 0.65f * p->bright;

    C->fill_rounded_rect(C->ctx, p->cavity, p->cavity_r, 8, (MkColor){8, 8, 8, 255});
    /* Pass 0: static cell housings (cached in Metal's static prefix); Pass 1: discs & axles. */
    const MkColor housing_col = {(uint8_t)(34 * amb), (uint8_t)(34 * amb), (uint8_t)(34 * amb), 255};
    for (int y = 0; y < L->height; y++) {
        float cy0 = L->matrix_y + (float)y * pitch + hinset;
        for (int x = 0; x < L->width; x++) {
            C->fill_rect(C->ctx, (MkRect){L->matrix_x + (float)x * pitch + hinset, cy0, housing, housing}, housing_col);
        }
    }
    for (int y = 0; y < L->height; y++) {
        float cy0 = L->matrix_y + (float)y * pitch;
        float my = cy0 + pitch * 0.5f;
        int imy = (int)roundf(my);
        for (int x = 0; x < L->width; x++) {
            const uint8_t *px = &p->pixels[((size_t)y * (size_t)L->width + (size_t)x) * 3];
            float target = luma(px[0], px[1], px[2]) > 64 ? 1.0f : 0.0f;
            float settled = target;
            float *t = p->dt < 0.0f ? &settled : &f[(size_t)y * (size_t)L->width + (size_t)x];
            if (t != &settled) *t = target > *t ? fminf(target, *t + step) : fmaxf(target, *t - step);

            /* rotating about a vertical axle: the disc narrows to edge-on, then shows its other face */
            float rx = (*t <= 0.0f || *t >= 1.0f)
                           ? disc_r
                           : fmaxf(disc_r * 0.08f, disc_r * fabsf(cosf(*t * MARKEE_PI)));
            MkColor c = *t >= 0.5f
                ? (MkColor){(uint8_t)(228 * amb), (uint8_t)(218 * amb), (uint8_t)(40 * amb), 255}
                : (MkColor){(uint8_t)(16 * amb), (uint8_t)(16 * amb), (uint8_t)(16 * amb), 255};
            float mx = L->matrix_x + (float)x * pitch + pitch * 0.5f;
            C->fill_ellipse(C->ctx, (int)roundf(mx), imy, rx, disc_r, c);
        }
    }
    if (detailed) {
        const float axle_t = fmaxf(1.0f, pitch * 0.04f);
        const float axle_h = disc_r * 1.05f;
        const MkColor axle_col = {70, 70, 70, 160};
        for (int y = 0; y < L->height; y++) {
            float my = L->matrix_y + ((float)y + 0.5f) * pitch;
            for (int x = 0; x < L->width; x++) {
                float mx = L->matrix_x + ((float)x + 0.5f) * pitch;
                C->draw_line(C->ctx, mx, my - axle_h, mx, my + axle_h, axle_t, axle_col);
            }
        }
    }
}

static void renderer_draw_canvas_locked(const MkCanvas *C, const MarkeeLayout *L, const uint8_t *pixels,
                                        uint8_t brightness, float dt, double now);

void renderer_draw_canvas(const MkCanvas *C,
                          const MarkeeLayout *L,
                          const uint8_t *pixels,
                          uint8_t brightness,
                          float dt,
                          double now) {
    if (!C || !L || !pixels) return;
    /* The window and GET /frame?rendered=1 (a server thread) share the animated styles' state. */
    static pthread_mutex_t draw_lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&draw_lock);
    renderer_draw_canvas_locked(C, L, pixels, brightness, dt, now);
    pthread_mutex_unlock(&draw_lock);
}

uint8_t *renderer_render_rgba(const MarkeeLayout *L, const uint8_t *pixels, uint8_t brightness, double now) {
    if (!L || !pixels) return NULL;
    MkSoftCanvas sc;
    if (!mk_soft_canvas_init(&sc, L->window_w, L->window_h)) return NULL;
    MkCanvas canvas = mk_soft_canvas(&sc);
    renderer_draw_canvas(&canvas, L, pixels, brightness, -1.0f, now);
    return mk_soft_canvas_take_rgba(&sc);
}

static void renderer_draw_canvas_locked(const MkCanvas *C,
                                        const MarkeeLayout *L,
                                        const uint8_t *pixels,
                                        uint8_t brightness,
                                        float dt,
                                        double now) {

    const float bright = (float)brightness / 100.0f;
    const float z = L->zoom;

    float body_r    = scale_roundness(0.22f, L->ref_body_h, L->body_w, L->body_h);
    float body_hi_r = scale_roundness(0.21f, L->ref_body_h, L->body_w - 3.0f, L->body_h - 3.5f);
    float shadow_r  = scale_roundness(0.24f, L->ref_body_h, L->body_w, L->body_h);
    float ref_face_h = L->ref_body_h - roundf(L->dpi * z * 0.095f) * 2.0f;
    float bezel_r   = scale_roundness(0.18f, ref_face_h + 4.0f, L->face_w + 4.0f, L->face_h + 4.0f);
    float face_r    = scale_roundness(0.16f, ref_face_h, L->face_w, L->face_h);

    /* 1. Backdrop: transparent in --borderless floating widget mode, dark matte desk otherwise */
    if (L->borderless) {
        C->clear(C->ctx, MK_COLOR_BLANK);
    } else {
        C->clear(C->ctx, (MkColor){26, 28, 33, 255});
    }

    /* 2. Soft layered drop shadow beneath the plastic casing */
    for (int s = 4; s >= 1; s--) {
        float spread = (float)s * 3.5f * z;
        MkRect shadow = {
            L->body_x - spread * 0.45f,
            L->body_y + (float)s * 3.2f * z,
            L->body_w + spread * 0.9f,
            L->body_h + spread * 0.45f
        };
        uint8_t alpha = (uint8_t)(38 - s * 7);
        C->fill_rounded_rect(C->ctx, shadow, shadow_r, 16, (MkColor){0, 0, 0, alpha});
    }

    /* 3. Molded PC/ABS plastic outer enclosure (themed palette) */
    MarkeeCaseTheme resolved_theme = (L->case_theme == MARKEE_CASE_AUTO)
                                         ? (g_system_dark_mode ? MARKEE_CASE_CHARCOAL : MARKEE_CASE_WHITE)
                                         : L->case_theme;
    MkColor shell_lower, shell_main, shell_hi, shell_contour, shell_bezel;
    switch (resolved_theme) {
        case MARKEE_CASE_CHARCOAL:
            shell_lower   = (MkColor){36, 38, 44, 255};
            shell_main    = (MkColor){56, 59, 66, 255};
            shell_hi      = (MkColor){88, 92, 102, 200};
            shell_contour = (MkColor){24, 26, 30, 220};
            shell_bezel   = (MkColor){42, 45, 51, 255};
            break;
        case MARKEE_CASE_ORANGE:
            shell_lower   = (MkColor){178, 70, 20, 255};
            shell_main    = (MkColor){236, 104, 36, 255};
            shell_hi      = (MkColor){252, 152, 92, 200};
            shell_contour = (MkColor){132, 50, 14, 220};
            shell_bezel   = (MkColor){192, 80, 26, 255};
            break;
        case MARKEE_CASE_RETRO:
            shell_lower   = (MkColor){158, 148, 128, 255};
            shell_main    = (MkColor){216, 206, 184, 255};
            shell_hi      = (MkColor){238, 230, 212, 200};
            shell_contour = (MkColor){122, 114, 98, 220};
            shell_bezel   = (MkColor){172, 162, 140, 255};
            break;
        case MARKEE_CASE_WHITE:
        default:
            shell_lower   = (MkColor){168, 164, 156, 255};
            shell_main    = (MkColor){230, 227, 220, 255};
            shell_hi      = (MkColor){248, 246, 242, 200};
            shell_contour = (MkColor){132, 129, 122, 220};
            shell_bezel   = (MkColor){180, 176, 168, 255};
            break;
    }

    MkRect body = {L->body_x, L->body_y, L->body_w, L->body_h};
    MkRect body_lower = {L->body_x, L->body_y + 2.0f * z, L->body_w, L->body_h};
    C->fill_rounded_rect(C->ctx, body_lower, body_r, 16, shell_lower);

    /* Main molded plastic shell */
    C->fill_rounded_rect(C->ctx, body, body_r, 16, shell_main);

    /* Top specular molded highlight rim */
    MkRect body_hi = {L->body_x + 1.5f * z, L->body_y + 1.5f * z,
                      L->body_w - 3.0f * z, L->body_h - 3.5f * z};
    C->stroke_rounded_rect(C->ctx, body_hi, body_hi_r, 16, fmaxf(1.0f, 1.5f * z), shell_hi);

    /* Outer subtle contour line */
    C->stroke_rounded_rect(C->ctx, body, body_r, 16, fmaxf(1.0f, 1.2f * z), shell_contour);

    /* 4. Inset black polycarbonate front faceplate with recessed bezel */
    float bpad = 2.0f * z;
    MkRect bezel_outer = {
        L->face_x - bpad, L->face_y - bpad,
        L->face_w + bpad * 2.0f, L->face_h + bpad * 2.0f
    };
    C->fill_rounded_rect(C->ctx, bezel_outer, bezel_r, 14, shell_bezel);

    MkRect face = {L->face_x, L->face_y, L->face_w, L->face_h};
    C->fill_rounded_rect(C->ctx, face, face_r, 14, (MkColor){18, 19, 23, 255});

    /* Subtle inner chamfer rim around the smoked polycarbonate panel */
    C->stroke_rounded_rect(C->ctx, face, face_r, 14, fmaxf(1.0f, 1.5f * z), (MkColor){44, 47, 54, 255});

    /* Deep black recessed LED cavity */
    float cavity_pad = fmaxf(3.0f * z, L->cell_pitch * 0.45f);
    MkRect cavity = {
        L->matrix_x - cavity_pad,
        L->matrix_y - cavity_pad,
        L->matrix_w + cavity_pad * 2.0f,
        L->matrix_h + cavity_pad * 2.0f
    };
    float ref_cavity_h = L->cell_pitch * (float)MARKEE_DEFAULT_HEIGHT + cavity_pad * 2.0f;
    float cavity_r = scale_roundness(0.08f, ref_cavity_h, cavity.w, cavity.h);
    /* Styles with their own opaque cavity fill skip the default dark cavity fill to avoid redundant overdraw. */
    bool custom_cavity = (L->pixel_shape == MARKEE_PIXEL_SMD ||
                          L->pixel_shape == MARKEE_PIXEL_LCD ||
                          L->pixel_shape == MARKEE_PIXEL_VFD ||
                          L->pixel_shape == MARKEE_PIXEL_PLASMA ||
                          L->pixel_shape == MARKEE_PIXEL_CRT ||
                          L->pixel_shape == MARKEE_PIXEL_FLIPDOT);
    if (!custom_cavity) {
        C->fill_rounded_rect(C->ctx, cavity, cavity_r, 8, (MkColor){8, 9, 11, 255});
    }
    C->stroke_rounded_rect(C->ctx, cavity, cavity_r, 8, fmaxf(1.0f, 1.0f * z), (MkColor){28, 30, 36, 255});

    /* 5. WxH LED Matrix rendering */
    MatrixPaint paint = {
        .C = C,
        .L = L,
        .pixels = pixels,
        .bright = bright,
        .dt = dt,
        .now = now,
        .cavity = cavity,
        .cavity_r = cavity_r,
    };
    if (brightness == 100) {
        for (int i = 0; i < 256; i++) paint.bright_lut[i] = (uint8_t)i;
    } else {
        for (int i = 0; i < 256; i++) paint.bright_lut[i] = (uint8_t)roundf((float)i * bright);
    }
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
    MkRect sheen = {L->face_x + 4.0f * z, L->face_y + 2.0f * z,
                    L->face_w - 8.0f * z, L->face_h * 0.28f};
    C->fill_gradient_v(C->ctx, (int)sheen.x, (int)sheen.y, (int)sheen.w, (int)sheen.h,
                       (MkColor){255, 255, 255, 13}, (MkColor){255, 255, 255, 0});
}

void renderer_draw(const MarkeeLayout *L,
                   const uint8_t *pixels,
                   uint8_t brightness) {
    renderer_draw_canvas(mk_win_canvas(), L, pixels, brightness,
                         mk_win_get_frame_time(), mk_win_get_time());
}
