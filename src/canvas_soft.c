#include "canvas_soft.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

/* Every antialiased shape is a signed distance field: coverage = clamp(0.5 - d, 0, 1) per pixel center. */
typedef enum { SOFT_RRECT, SOFT_STROKE, SOFT_ELLIPSE, SOFT_LINE } SoftKind;

typedef struct {
    SoftKind kind;
    float cx, cy, hx, hy;   /* center and half extents (LINE: half of the segment vector) */
    float rad, thick;
} SoftShape;

static void blend(MkSoftCanvas *sc, int x, int y, MkColor c, float cov) {
    float sa = ((float)c.a / 255.0f) * cov;
    if (sa <= 0.0f) return;
    if (sa > 1.0f) sa = 1.0f;
    uint8_t *d = &sc->px[((size_t)y * (size_t)sc->w + (size_t)x) * 4];
    float inv = 1.0f - sa;
    d[0] = (uint8_t)lroundf((float)c.r * sa + (float)d[0] * inv);
    d[1] = (uint8_t)lroundf((float)c.g * sa + (float)d[1] * inv);
    d[2] = (uint8_t)lroundf((float)c.b * sa + (float)d[2] * inv);
    d[3] = (uint8_t)lroundf(255.0f * sa + (float)d[3] * inv);
}

static float sd_rrect(float px, float py, float hx, float hy, float r) {
    float qx = fabsf(px) - hx + r;
    float qy = fabsf(py) - hy + r;
    float ox = fmaxf(qx, 0.0f), oy = fmaxf(qy, 0.0f);
    return sqrtf(ox * ox + oy * oy) + fminf(fmaxf(qx, qy), 0.0f) - r;
}

static float shape_distance(const SoftShape *s, float px, float py) {
    float x = px - s->cx, y = py - s->cy;
    switch (s->kind) {
        case SOFT_RRECT:
            return sd_rrect(x, y, s->hx, s->hy, s->rad);
        case SOFT_STROKE: {  /* band of width thick just inside the outline */
            float d = sd_rrect(x, y, s->hx, s->hy, s->rad);
            return fmaxf(d, -(d + s->thick));
        }
        case SOFT_ELLIPSE: {
            float k = sqrtf((x * x) / (s->hx * s->hx) + (y * y) / (s->hy * s->hy));
            return (k - 1.0f) * fminf(s->hx, s->hy);
        }
        case SOFT_LINE: {
            float len2 = s->hx * s->hx + s->hy * s->hy;
            float t = (x * s->hx + y * s->hy) / len2;
            t = fmaxf(-1.0f, fminf(1.0f, t));
            float dx = x - t * s->hx, dy = y - t * s->hy;
            return sqrtf(dx * dx + dy * dy) - s->rad;
        }
    }
    return 1.0f;
}

static void draw_shape(MkSoftCanvas *sc, const SoftShape *s, MkColor c) {
    float ex = fabsf(s->hx) + s->rad + 1.0f, ey = fabsf(s->hy) + s->rad + 1.0f;
    float fx0 = floorf(s->cx - ex), fx1 = ceilf(s->cx + ex);
    float fy0 = floorf(s->cy - ey), fy1 = ceilf(s->cy + ey);
    int x0 = fx0 < 0.0f ? 0 : (int)fx0;
    int y0 = fy0 < 0.0f ? 0 : (int)fy0;
    int x1 = fx1 > (float)sc->w ? sc->w : (int)fx1;
    int y1 = fy1 > (float)sc->h ? sc->h : (int)fy1;
    for (int y = y0; y < y1; y++) {
        for (int x = x0; x < x1; x++) {
            float cov = 0.5f - shape_distance(s, (float)x + 0.5f, (float)y + 0.5f);
            if (cov > 0.0f) blend(sc, x, y, c, cov > 1.0f ? 1.0f : cov);
        }
    }
}

/* Pixels whose centers fall inside [a, b): flat rects tile without seams, like the Metal backend. */
static void span(float a, float b, int limit, int *lo, int *hi) {
    float l = ceilf(a - 0.5f), h = ceilf(b - 0.5f);
    *lo = l < 0.0f ? 0 : (l > (float)limit ? limit : (int)l);
    *hi = h < 0.0f ? 0 : (h > (float)limit ? limit : (int)h);
}

static float rounded_radius(float w, float h, float roundness) {
    if (w <= 0.0f || h <= 0.0f || roundness <= 0.0f) return 0.0f;
    float max_r = (w < h ? w : h) * 0.5f;
    float r = roundness * max_r;
    if (r > max_r) r = max_r;
    return r <= 0.01f ? 0.0f : r;
}

static void soft_clear(void *ctx, MkColor color) {
    MkSoftCanvas *sc = ctx;
    float a = (float)color.a / 255.0f;
    uint8_t p[4] = {(uint8_t)lroundf((float)color.r * a), (uint8_t)lroundf((float)color.g * a),
                    (uint8_t)lroundf((float)color.b * a), color.a};
    size_t n = (size_t)sc->w * (size_t)sc->h;
    for (size_t i = 0; i < n; i++) memcpy(&sc->px[i * 4], p, 4);
}

static void soft_fill_rect(void *ctx, MkRect r, MkColor color) {
    MkSoftCanvas *sc = ctx;
    if (r.w <= 0.0f || r.h <= 0.0f || color.a == 0) return;
    int x0, x1, y0, y1;
    span(r.x, r.x + r.w, sc->w, &x0, &x1);
    span(r.y, r.y + r.h, sc->h, &y0, &y1);
    for (int y = y0; y < y1; y++)
        for (int x = x0; x < x1; x++) blend(sc, x, y, color, 1.0f);
}

static void soft_stroke_rect(void *ctx, MkRect r, float thick, MkColor color) {
    if (r.w <= 0.0f || r.h <= 0.0f || thick <= 0.0f || color.a == 0) return;
    if (thick * 2.0f >= r.w || thick * 2.0f >= r.h) {
        soft_fill_rect(ctx, r, color);
        return;
    }
    SoftShape s = {SOFT_STROKE, r.x + r.w * 0.5f, r.y + r.h * 0.5f, r.w * 0.5f, r.h * 0.5f, 0.0f, thick};
    draw_shape(ctx, &s, color);
}

static void soft_fill_rounded_rect(void *ctx, MkRect r, float roundness, int segments, MkColor color) {
    (void)segments;
    if (r.w <= 0.0f || r.h <= 0.0f || color.a == 0) return;
    float rad = rounded_radius(r.w, r.h, roundness);
    if (rad <= 0.0f) {
        soft_fill_rect(ctx, r, color);
        return;
    }
    SoftShape s = {SOFT_RRECT, r.x + r.w * 0.5f, r.y + r.h * 0.5f, r.w * 0.5f, r.h * 0.5f, rad, 0.0f};
    draw_shape(ctx, &s, color);
}

static void soft_stroke_rounded_rect(void *ctx, MkRect r, float roundness, int segments, float thick, MkColor color) {
    if (r.w <= 0.0f || r.h <= 0.0f || thick <= 0.0f || color.a == 0) return;
    if (thick * 2.0f >= r.w || thick * 2.0f >= r.h) {
        soft_fill_rounded_rect(ctx, r, roundness, segments, color);
        return;
    }
    SoftShape s = {SOFT_STROKE, r.x + r.w * 0.5f, r.y + r.h * 0.5f, r.w * 0.5f, r.h * 0.5f,
                   rounded_radius(r.w, r.h, roundness), thick};
    draw_shape(ctx, &s, color);
}

static void soft_gradient(MkSoftCanvas *sc, int x, int y, int w, int h, MkColor a, MkColor b, bool horizontal) {
    if (w <= 0 || h <= 0 || (a.a == 0 && b.a == 0)) return;
    int x0 = x < 0 ? 0 : x, y0 = y < 0 ? 0 : y;
    int x1 = (w > sc->w - x) ? sc->w : x + w;
    int y1 = (h > sc->h - y) ? sc->h : y + h;
    for (int j = y0; j < y1; j++) {
        for (int i = x0; i < x1; i++) {
            float t = horizontal ? ((float)(i - x) + 0.5f) / (float)w : ((float)(j - y) + 0.5f) / (float)h;
            MkColor c = {
                (uint8_t)lroundf((float)a.r + ((float)b.r - (float)a.r) * t),
                (uint8_t)lroundf((float)a.g + ((float)b.g - (float)a.g) * t),
                (uint8_t)lroundf((float)a.b + ((float)b.b - (float)a.b) * t),
                (uint8_t)lroundf((float)a.a + ((float)b.a - (float)a.a) * t),
            };
            blend(sc, i, j, c, 1.0f);
        }
    }
}

static void soft_fill_gradient_h(void *ctx, int x, int y, int w, int h, MkColor left, MkColor right) {
    soft_gradient(ctx, x, y, w, h, left, right, true);
}

static void soft_fill_gradient_v(void *ctx, int x, int y, int w, int h, MkColor top, MkColor bottom) {
    soft_gradient(ctx, x, y, w, h, top, bottom, false);
}

static void soft_fill_circle(void *ctx, float cx, float cy, float radius, MkColor color) {
    if (radius <= 0.0f || color.a == 0) return;
    SoftShape s = {SOFT_RRECT, cx, cy, radius, radius, radius, 0.0f};
    draw_shape(ctx, &s, color);
}

static void soft_stroke_circle(void *ctx, float cx, float cy, float radius, MkColor color) {
    if (radius <= 0.0f || color.a == 0) return;
    float r_out = radius + 0.5f;
    SoftShape s = {radius <= 0.5f ? SOFT_RRECT : SOFT_STROKE, cx, cy, r_out, r_out, r_out, 1.0f};
    draw_shape(ctx, &s, color);
}

static void soft_fill_ellipse(void *ctx, int cx, int cy, float rx, float ry, MkColor color) {
    if (rx <= 0.0f || ry <= 0.0f || color.a == 0) return;
    SoftShape s = {SOFT_ELLIPSE, (float)cx, (float)cy, rx, ry, 0.0f, 0.0f};
    draw_shape(ctx, &s, color);
}

static void soft_draw_line(void *ctx, float x1, float y1, float x2, float y2, float thick, MkColor color) {
    if (thick <= 0.0f || color.a == 0) return;
    float dx = x2 - x1, dy = y2 - y1;
    if (dx * dx + dy * dy <= 1e-12f) return;
    SoftShape s = {SOFT_LINE, (x1 + x2) * 0.5f, (y1 + y2) * 0.5f, dx * 0.5f, dy * 0.5f, thick * 0.5f, 0.0f};
    draw_shape(ctx, &s, color);
}

bool mk_soft_canvas_init(MkSoftCanvas *sc, int w, int h) {
    if (!sc) return false;
    sc->w = sc->h = 0;
    sc->px = NULL;
    if (w <= 0 || h <= 0) return false;
    sc->px = calloc((size_t)w * (size_t)h, 4);
    if (!sc->px) return false;
    sc->w = w;
    sc->h = h;
    return true;
}

MkCanvas mk_soft_canvas(MkSoftCanvas *sc) {
    return (MkCanvas){
        .ctx                 = sc,
        .clear               = soft_clear,
        .fill_rect           = soft_fill_rect,
        .stroke_rect         = soft_stroke_rect,
        .fill_rounded_rect   = soft_fill_rounded_rect,
        .stroke_rounded_rect = soft_stroke_rounded_rect,
        .fill_gradient_h     = soft_fill_gradient_h,
        .fill_gradient_v     = soft_fill_gradient_v,
        .fill_circle         = soft_fill_circle,
        .stroke_circle       = soft_stroke_circle,
        .fill_ellipse        = soft_fill_ellipse,
        .draw_line           = soft_draw_line,
    };
}

uint8_t *mk_soft_canvas_take_rgba(MkSoftCanvas *sc) {
    if (!sc || !sc->px) return NULL;
    size_t n = (size_t)sc->w * (size_t)sc->h;
    for (size_t i = 0; i < n; i++) {
        uint8_t *p = &sc->px[i * 4];
        if (p[3] == 0 || p[3] == 255) continue;
        for (int k = 0; k < 3; k++) {
            unsigned v = ((unsigned)p[k] * 255u + p[3] / 2u) / p[3];
            p[k] = (uint8_t)(v > 255u ? 255u : v);
        }
    }
    uint8_t *out = sc->px;
    sc->px = NULL;
    sc->w = sc->h = 0;
    return out;
}

void mk_soft_canvas_free(MkSoftCanvas *sc) {
    if (!sc) return;
    free(sc->px);
    sc->px = NULL;
    sc->w = sc->h = 0;
}
