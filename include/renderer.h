#ifndef MARKEE_RENDERER_H
#define MARKEE_RENDERER_H

#include <stdbool.h>
#include <stdint.h>

#include "canvas.h"
#include "config.h"

typedef enum {
    MARKEE_PIXEL_SQUARE = 0,
    MARKEE_PIXEL_CIRCLE,
    MARKEE_PIXEL_SMD,
    MARKEE_PIXEL_BULB,
    MARKEE_PIXEL_LCD,
    MARKEE_PIXEL_VFD,
    MARKEE_PIXEL_INCANDESCENT,
    MARKEE_PIXEL_PLASMA,
    MARKEE_PIXEL_CRT,
    MARKEE_PIXEL_FLIPDOT,
    MARKEE_PIXEL_COUNT
} MarkeePixelShape;

typedef enum {
    MARKEE_CASE_WHITE = 0,
    MARKEE_CASE_CHARCOAL,
    MARKEE_CASE_ORANGE,
    MARKEE_CASE_RETRO,
    MARKEE_CASE_AUTO,
    MARKEE_CASE_COUNT
} MarkeeCaseTheme;

typedef struct {
    int width;
    int height;
    float zoom;
    MarkeePixelShape pixel_shape;
    MarkeeCaseTheme case_theme;
    bool borderless;

    int window_w;
    int window_h;
    float dpi;

    /* Reference 72x16 body height at current DPI*zoom (for consistent corner radii) */
    float ref_body_h;

    /* Outer plastic casing rect */
    float body_x;
    float body_y;
    float body_w;
    float body_h;

    /* Black front polycarbonate faceplate rect */
    float face_x;
    float face_y;
    float face_w;
    float face_h;

    /* Recessed WxH LED matrix active area */
    float matrix_x;
    float matrix_y;
    float matrix_w;
    float matrix_h;

    float cell_pitch;
} MarkeeLayout;

typedef enum {
    MARKEE_CORNER_CENTER = 0,
    MARKEE_CORNER_TOP_LEFT,
    MARKEE_CORNER_TOP_RIGHT,
    MARKEE_CORNER_BOTTOM_LEFT,
    MARKEE_CORNER_BOTTOM_RIGHT,
    MARKEE_CORNER_TOP,
    MARKEE_CORNER_BOTTOM,
    MARKEE_CORNER_LEFT,
    MARKEE_CORNER_RIGHT
} MarkeeWindowCorner;

/* --layer-shell: draw on a native Wayland layer surface (wlayer.h) instead of a window. */
typedef enum {
    MARKEE_LAYER_OFF = 0,
    MARKEE_LAYER_BACKGROUND,
    MARKEE_LAYER_BOTTOM,
    MARKEE_LAYER_TOP,
    MARKEE_LAYER_OVERLAY
} MarkeeLayerShell;

typedef struct {
    bool always_on_top;
    bool borderless;
    bool has_position;
    bool center_x;
    bool center_y;
    bool from_right;
    bool from_bottom;
    int pos_x;
    int pos_y;
    MarkeeWindowCorner corner;
    MarkeeCaseTheme case_theme;
    MarkeeLayerShell layer_shell;
} MarkeeWindowOpts;

/* Parse a pixel style name (case-insensitive), and name one; P cycles through them in enum order. */
bool renderer_parse_pixel_shape(const char *s, MarkeePixelShape *out_shape);
const char *renderer_pixel_shape_name(MarkeePixelShape shape);

/* Parse an enclosure color theme ("white", "charcoal"/"black"/"dark", "orange", "retro"/"beige"). */
bool renderer_parse_case_theme(const char *s, MarkeeCaseTheme *out_theme);
const char *renderer_case_theme_name(MarkeeCaseTheme theme);

/* Parse a named anchor / compass direction:
 *   Compass:     nw, n, ne, w, c, e, sw, s, se (and full names north, northwest, ...)
 *   Descriptive: top-left (tl), top (top-center), top-right (tr),
 *                left (middle-left/center-left), center (middle), right (middle-right/center-right),
 *                bottom-left (bl), bottom (bottom-center), bottom-right (br). */
bool renderer_parse_corner(const char *s, MarkeeWindowCorner *out_corner);

/* Parse a unified window position string into opts:
 *   - Named anchor / compass direction (e.g. "nw", "se", "n", "w", "center", "top-right")
 *   - Pixel coordinates "X,Y" where negative values measure inward from the right/bottom
 *     screen edge (e.g. "-10,10", "10,-20", "-0,-0") and either axis may be "center"/"c" */
bool renderer_parse_position(const char *s, MarkeeWindowOpts *out_opts);

/* Compute initial window (x, y) on a mon_w x mon_h monitor from opts. */
void renderer_compute_window_position(int mon_w, int mon_h, int win_w, int win_h,
                                      const MarkeeWindowOpts *opts,
                                      int *out_x, int *out_y);

/* Logical DPI from a monitor's point width and physical width in mm; 0 if unknown or implausible. */
float renderer_detect_dpi(int monitor_w, int monitor_phys_w_mm);

/* Compute layout for resolution (width x height), zoom factor, pixel shape, and logical DPI
 * (or auto-detect DPI when override_dpi <= 0). */
MarkeeLayout renderer_compute_layout(int width, int height, float zoom,
                                     MarkeePixelShape pixel_shape,
                                     float override_dpi,
                                     int monitor_w, int monitor_phys_w_mm);

/* Trim unused top/side desk margins when L->borderless is true so the transparent window
 * tightly hugs the visible molded enclosure (avoiding dead space under OS menu bars). */
void renderer_apply_borderless_margins(MarkeeLayout *L);

/* Initialize the display window calibrated for the given resolution, zoom level, pixel shape, and window options. */
MarkeeLayout renderer_init_window_ex(int width, int height, float zoom,
                                     MarkeePixelShape pixel_shape,
                                     const char *host, uint16_t port,
                                     float override_dpi,
                                     const MarkeeWindowOpts *opts);

/* Set whether the OS is currently in Dark Mode (used when case_theme == MARKEE_CASE_AUTO). */
void renderer_set_system_dark_mode(bool dark);

/* Toggle the OS always-on-top window flag at runtime. */
void renderer_set_always_on_top(bool enabled);

/* Resize the display window smoothly to new_zoom (clamped to MARKEE_MIN_ZOOM..MARKEE_MAX_ZOOM),
 * keeping the enclosure centered on its current screen position. Returns true if zoom changed. */
bool renderer_set_zoom(MarkeeLayout *layout, float new_zoom);

/* Parse off/none/false, on/true (= bottom), background, bottom, top, overlay. */
bool renderer_parse_layer_shell(const char *s, MarkeeLayerShell *out);
const char *renderer_layer_shell_name(MarkeeLayerShell layer);

/* Whether the GUI is on a Wayland layer surface rather than a window. */
bool renderer_is_layer_shell(void);

/* Per-frame hooks for the GUI loop. frame_begin handles window-close and layer-surface
 * events (and may update *layout when the output scale changes); false means quit. */
bool renderer_frame_begin(MarkeeLayout *layout);
void renderer_frame_draw(const MarkeeLayout *layout, const uint8_t *pixels, uint8_t brightness);
void renderer_close_window(void);

/* Keyboard input from the window, or from the layer surface once it has focus. */
bool renderer_key_pressed(int key);
bool renderer_key_down(int key);

/* Compute the aspect-locked zoom factor from desired enclosure dimensions (want_w, want_h)
 * given unit (zoom=1.0) enclosure dimensions, clamped to MARKEE_MIN_ZOOM..MARKEE_MAX_ZOOM
 * and rounded to 0.01 so config.ini's `zoom = X.XX` reproduces the exact window size. */
float renderer_compute_resize_zoom(float unit_body_w, float unit_body_h,
                                   float want_w, float want_h);

/* Handle corner-drag window resizing while preserving aspect ratio and pixel count.
 * Updates *layout in place; sets *out_finished (if non-NULL) to true on the frame a resize
 * completes with a changed zoom. Returns true while a corner resize is active. */
bool renderer_handle_resize(MarkeeLayout *layout, bool *out_finished);

/* Handle click-and-drag window repositioning when running in --borderless mode.
 * Returns true while a drag gesture is actively moving the window. */
bool renderer_handle_drag(const MarkeeLayout *layout);

/* Poll for a clean mouse click on the LED matrix or enclosure bezel (ignoring drag gestures).
 * Returns: 0 = no click, 1 = LED matrix click (sets *out_x, *out_y, *out_btn),
 *          2 = bezel click (sets *out_btn). */
int renderer_poll_click(const MarkeeLayout *layout, int *out_x, int *out_y, const char **out_btn);

/* One frame of an exponential fade from cur toward target: rise_s / fall_s are the time constants
 * for going up and down (filament bulbs heat faster than they cool). */
float renderer_fade_step(float cur, float target, float dt, float rise_s, float fall_s);

/* Draw one frame of the plastic-encased LED display to an arbitrary 2D canvas backend. */
void renderer_draw_canvas(const MkCanvas *canvas,
                          const MarkeeLayout *layout,
                          const uint8_t *pixels,
                          uint8_t brightness,
                          float dt,
                          double now);

/* Draw the full window (case, bezel, LEDs) with the software canvas, as a still frame.
 * Returns straight-alpha RGBA8 of layout->window_w x window_h (caller frees), or NULL. */
uint8_t *renderer_render_rgba(const MarkeeLayout *layout, const uint8_t *pixels, uint8_t brightness, double now);

/* Draw one frame of the plastic-encased LED display onto the active window canvas. */
void renderer_draw(const MarkeeLayout *layout,
                   const uint8_t *pixels,
                   uint8_t brightness);

#endif /* MARKEE_RENDERER_H */
