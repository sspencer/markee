#ifndef MARKEE_CANVAS_H
#define MARKEE_CANVAS_H

#include <stdint.h>

typedef struct {
    uint8_t r;
    uint8_t g;
    uint8_t b;
    uint8_t a;
} MkColor;

typedef struct {
    float x;
    float y;
    float w;
    float h;
} MkRect;

typedef struct {
    float x;
    float y;
} MkVec2;

#define MK_COLOR_BLANK ((MkColor){0, 0, 0, 0})

/* Minimal 2D vector drawing backend consumed by renderer.c.
 * Every pixel style and molded case theme draws exclusively through this vtable
 * so graphics backends (Raylib/OpenGL, CoreGraphics/Metal, Cairo/software) can
 * be swapped without duplicating any display rendering logic. */
typedef struct MkCanvas {
    void *ctx;
    void (*clear)(void *ctx, MkColor color);
    /* Flat rects and gradients may have hard (non-antialiased) edges, so adjacent cells tile without seams. */
    void (*fill_rect)(void *ctx, MkRect r, MkColor color);
    void (*stroke_rect)(void *ctx, MkRect r, float thick, MkColor color);
    /* segments is advisory: tessellating backends use it per corner; SDF backends (Metal) ignore it. */
    void (*fill_rounded_rect)(void *ctx, MkRect r, float roundness, int segments, MkColor color);
    void (*stroke_rounded_rect)(void *ctx, MkRect r, float roundness, int segments, float thick, MkColor color);
    void (*fill_gradient_h)(void *ctx, int x, int y, int w, int h, MkColor left, MkColor right);
    void (*fill_gradient_v)(void *ctx, int x, int y, int w, int h, MkColor top, MkColor bottom);
    void (*fill_circle)(void *ctx, float cx, float cy, float radius, MkColor color);
    void (*stroke_circle)(void *ctx, float cx, float cy, float radius, MkColor color);
    void (*fill_ellipse)(void *ctx, int cx, int cy, float rx, float ry, MkColor color);
    void (*draw_line)(void *ctx, float x1, float y1, float x2, float y2, float thick, MkColor color);
} MkCanvas;

#endif /* MARKEE_CANVAS_H */
