#define _POSIX_C_SOURCE 200809L

#include "platform_win.h"

#include <stdlib.h>
#include <time.h>

/* No-op platform window & canvas backend for unit tests and fuzz harnesses.
 * Linking this instead of backend_raylib.c proves core modules have zero Raylib dependency. */

static void noop_clear(void *ctx, MkColor color) { (void)ctx; (void)color; }
static void noop_fill_rect(void *ctx, MkRect r, MkColor color) { (void)ctx; (void)r; (void)color; }
static void noop_stroke_rect(void *ctx, MkRect r, float thick, MkColor color) { (void)ctx; (void)r; (void)thick; (void)color; }
static void noop_fill_rounded_rect(void *ctx, MkRect r, float roundness, int segments, MkColor color) {
    (void)ctx; (void)r; (void)roundness; (void)segments; (void)color;
}
static void noop_stroke_rounded_rect(void *ctx, MkRect r, float roundness, int segments, float thick, MkColor color) {
    (void)ctx; (void)r; (void)roundness; (void)segments; (void)thick; (void)color;
}
static void noop_fill_gradient_h(void *ctx, int x, int y, int w, int h, MkColor left, MkColor right) {
    (void)ctx; (void)x; (void)y; (void)w; (void)h; (void)left; (void)right;
}
static void noop_fill_gradient_v(void *ctx, int x, int y, int w, int h, MkColor top, MkColor bottom) {
    (void)ctx; (void)x; (void)y; (void)w; (void)h; (void)top; (void)bottom;
}
static void noop_fill_circle(void *ctx, float cx, float cy, float radius, MkColor color) {
    (void)ctx; (void)cx; (void)cy; (void)radius; (void)color;
}
static void noop_stroke_circle(void *ctx, float cx, float cy, float radius, MkColor color) {
    (void)ctx; (void)cx; (void)cy; (void)radius; (void)color;
}
static void noop_fill_ellipse(void *ctx, int cx, int cy, float rx, float ry, MkColor color) {
    (void)ctx; (void)cx; (void)cy; (void)rx; (void)ry; (void)color;
}
static void noop_draw_line(void *ctx, float x1, float y1, float x2, float y2, float thick, MkColor color) {
    (void)ctx; (void)x1; (void)y1; (void)x2; (void)y2; (void)thick; (void)color;
}

static const MkCanvas g_noop_canvas = {
    .ctx                 = NULL,
    .clear               = noop_clear,
    .fill_rect           = noop_fill_rect,
    .stroke_rect         = noop_stroke_rect,
    .fill_rounded_rect   = noop_fill_rounded_rect,
    .stroke_rounded_rect = noop_stroke_rounded_rect,
    .fill_gradient_h     = noop_fill_gradient_h,
    .fill_gradient_v     = noop_fill_gradient_v,
    .fill_circle         = noop_fill_circle,
    .stroke_circle       = noop_stroke_circle,
    .fill_ellipse        = noop_fill_ellipse,
    .draw_line           = noop_draw_line,
};

void mk_win_init(int width, int height, const char *title, unsigned int flags, int target_fps) {
    (void)width; (void)height; (void)title; (void)flags; (void)target_fps;
}
void mk_win_close(void) {}
bool mk_win_should_close(void) { return true; }
void mk_win_poll_events(void) {}

void mk_win_set_size(int width, int height) { (void)width; (void)height; }
void mk_win_set_position(int x, int y) { (void)x; (void)y; }
MkVec2 mk_win_get_position(void) { return (MkVec2){0.0f, 0.0f}; }
void mk_win_get_size(int *out_w, int *out_h) { *out_w = 0; *out_h = 0; }
void mk_win_get_monitor_info(int *out_w, int *out_h, int *out_phys_w_mm) {
    if (out_w) *out_w = 0;
    if (out_h) *out_h = 0;
    if (out_phys_w_mm) *out_phys_w_mm = 0;
}
void mk_win_set_topmost(bool enabled) { (void)enabled; }
void mk_win_set_focused(void) {}
void mk_win_set_exit_key(int key) { (void)key; }
void *mk_win_get_native_handle(void) { return NULL; }
uint32_t mk_win_get_window_id(void) { return 0; }

MkVec2 mk_win_mouse_pos(void) { return (MkVec2){0.0f, 0.0f}; }
bool mk_win_mouse_pressed(int button) { (void)button; return false; }
bool mk_win_mouse_down(int button) { (void)button; return false; }
bool mk_win_mouse_released(int button) { (void)button; return false; }
void mk_win_set_cursor(int cursor) { (void)cursor; }
bool mk_win_key_pressed(int key) { (void)key; return false; }
bool mk_win_key_down(int key) { (void)key; return false; }
bool mk_win_has_dropped_files(void) { return false; }
MkDroppedFiles mk_win_load_dropped_files(void) { MkDroppedFiles f = {0}; return f; }
void mk_win_unload_dropped_files(MkDroppedFiles *files) { (void)files; }

double mk_win_get_time(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0.0;
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}
float mk_win_get_frame_time(void) { return 1.0f / 60.0f; }

void mk_win_begin_frame(void) {}
void mk_win_end_frame(void) {}
const MkCanvas *mk_win_canvas(void) { return &g_noop_canvas; }
bool mk_win_retains_frame(void) { return false; }
bool mk_win_take_surface_dirty(void) { return true; }

MkOffscreenTarget *mk_win_offscreen_create(int width, int height) { (void)width; (void)height; return NULL; }
void mk_win_offscreen_destroy(MkOffscreenTarget *rt) { (void)rt; }
const MkCanvas *mk_win_offscreen_begin(MkOffscreenTarget *rt) { (void)rt; return NULL; }
uint8_t *mk_win_offscreen_end_readback(MkOffscreenTarget *rt, int *out_w, int *out_h, bool *out_bottom_up) {
    (void)rt;
    if (out_w) *out_w = 0;
    if (out_h) *out_h = 0;
    if (out_bottom_up) *out_bottom_up = false;
    return NULL;
}
void mk_win_offscreen_free_pixels(uint8_t *pixels) { free(pixels); }
