#ifndef MARKEE_DRAW_H
#define MARKEE_DRAW_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "display.h"

typedef struct {
    uint8_t r;
    uint8_t g;
    uint8_t b;
} MarkeeColor;

/* Parse a color string: hex with optional "#" or "0x" prefix in 3- or 6-digit form
 * ("#FFF", "#00FF00", "0x00ff00", "00ff00") or a named color ("white", "amber", ...). */
bool draw_parse_color_string(const char *s, MarkeeColor *out);

/* Render bitmap text directly into an RGB pixel buffer (returns pixel width of rendered text).
 * Supported fonts: "4x6"/"3x5" ("small"), "5x7"/"6x8" ("medium"/"default"), "prop", "8x11"/"8x8" ("large"/"bold"). */
int draw_measure_text(const char *text, const char *font);
void draw_render_text_buf(uint8_t *buf, int buf_w, int buf_h,
                          int x, int y, const char *text, const char *font,
                          MarkeeColor color);
void draw_render_text_buf_clipped(uint8_t *buf, int buf_w, int buf_h,
                                  int x, int y, const char *text, const char *font,
                                  MarkeeColor color,
                                  int clip_x, int clip_y, int clip_w, int clip_h);

/* Execute a /draw JSON payload against the display.
 * The JSON body must be a non-empty array of one or more draw operation objects:
 *   [ { "op": "rect", ... }, { "op": "text", ... } ]
 * Supported ops: line, rect, oval, polygon, text, pixel, clear, image.
 * Execution is atomic: if any op in the array is invalid, the display is unchanged.
 * On success, returns true and sets *out_ops_executed (if non-NULL).
 * On error, returns false and writes a human-readable message into err_buf. */
bool draw_exec_json(MarkeeDisplay *disp, const char *json_body, size_t json_len,
                    int *out_ops_executed, char *err_buf, size_t err_size);

/* Same as draw_exec_json(), but when ttl_sec > 0 runs as a transient notification that
 * restores the previous display state once ttl_sec elapses. */
bool draw_exec_json_ttl(MarkeeDisplay *disp, const char *json_body, size_t json_len,
                        double ttl_sec, int *out_ops_executed, char *err_buf, size_t err_size);

/* Extended variant supporting ttl_sec (restore previous state on expiry) or
 * clear_after_sec (clear display to black on expiry unless another draw occurs). */
bool draw_exec_json_ex(MarkeeDisplay *disp, const char *json_body, size_t json_len,
                       double ttl_sec, double clear_after_sec,
                       int *out_ops_executed, char *err_buf, size_t err_size);

/* Run draw operations into buf (a width x height RGB24 frame of disp) without touching the
 * display state. Live ops (scrolling text, clock/countdown widgets, GIFs) are ignored. Used by
 * the built-in programs (see programs.h), which render every frame. */
bool draw_render_json_buf(MarkeeDisplay *disp, const char *json_body, size_t json_len, uint8_t *buf,
                          char *err_buf, size_t err_size);

#endif /* MARKEE_DRAW_H */
