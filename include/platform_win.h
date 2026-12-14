#ifndef MARKEE_PLATFORM_WIN_H
#define MARKEE_PLATFORM_WIN_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "canvas.h"

/* Window creation flags */
enum {
    MK_WIN_FLAG_HIGHDPI    = 1u << 0,
    MK_WIN_FLAG_MSAA_4X    = 1u << 1,
    MK_WIN_FLAG_TOPMOST    = 1u << 2,
    MK_WIN_FLAG_BORDERLESS = 1u << 3,
    MK_WIN_FLAG_HIDDEN     = 1u << 4,
};

/* Mouse buttons */
enum {
    MK_MOUSE_LEFT  = 0,
    MK_MOUSE_RIGHT = 1,
};

/* Cursor shapes */
enum {
    MK_CURSOR_DEFAULT     = 0,
    MK_CURSOR_RESIZE_NWSE = 1,
    MK_CURSOR_RESIZE_NESW = 2,
};

/* Platform-neutral key codes (ASCII for printable keys, GLFW-compatible for special keys). */
enum {
    MK_KEY_NULL          = 0,
    MK_KEY_SPACE         = 32,
    MK_KEY_MINUS         = 45,
    MK_KEY_ZERO          = 48,
    MK_KEY_ONE           = 49,
    MK_KEY_TWO           = 50,
    MK_KEY_THREE         = 51,
    MK_KEY_EQUAL         = 61,
    MK_KEY_C             = 67,
    MK_KEY_D             = 68,
    MK_KEY_K             = 75,
    MK_KEY_M             = 77,
    MK_KEY_P             = 80,
    MK_KEY_Q             = 81,
    MK_KEY_R             = 82,
    MK_KEY_T             = 84,
    MK_KEY_ESCAPE        = 256,
    MK_KEY_ENTER         = 257,
    MK_KEY_F1            = 290,
    MK_KEY_F11           = 300,
    MK_KEY_F12           = 301,
    MK_KEY_KP_1          = 321,
    MK_KEY_KP_2          = 322,
    MK_KEY_KP_3          = 323,
    MK_KEY_KP_SUBTRACT   = 333,
    MK_KEY_KP_ADD        = 334,
    MK_KEY_KP_ENTER      = 335,
    MK_KEY_LEFT_SHIFT    = 340,
    MK_KEY_LEFT_CONTROL  = 341,
    MK_KEY_LEFT_ALT      = 342,
    MK_KEY_LEFT_SUPER    = 343,
    MK_KEY_RIGHT_SHIFT   = 344,
    MK_KEY_RIGHT_CONTROL = 345,
    MK_KEY_RIGHT_ALT     = 346,
    MK_KEY_RIGHT_SUPER   = 347,
};

typedef struct {
    char **paths;
    size_t count;
    void *internal;
} MkDroppedFiles;

typedef struct MkOffscreenTarget MkOffscreenTarget;

/* Window lifecycle */
void mk_win_init(int width, int height, const char *title, unsigned int flags, int target_fps);
void mk_win_close(void);
bool mk_win_should_close(void);
void mk_win_poll_events(void);

/* Window geometry, monitor info, and OS state */
void mk_win_set_size(int width, int height);
void mk_win_set_position(int x, int y);
MkVec2 mk_win_get_position(void);
/* Current drawable size in logical points; 0x0 when the backend can't tell. */
void mk_win_get_size(int *out_w, int *out_h);
void mk_win_get_monitor_info(int *out_w, int *out_h, int *out_phys_w_mm);
void mk_win_set_topmost(bool enabled);
void mk_win_set_focused(void);
void mk_win_set_exit_key(int key);
void *mk_win_get_native_handle(void);
/* OS window ID for screen capture (CGWindowID on macOS); 0 when unavailable or headless. */
uint32_t mk_win_get_window_id(void);

/* Pointer, keyboard, and drag-and-drop input */
MkVec2 mk_win_mouse_pos(void);
bool mk_win_mouse_pressed(int button);
bool mk_win_mouse_down(int button);
bool mk_win_mouse_released(int button);
void mk_win_set_cursor(int cursor);
bool mk_win_key_pressed(int key);
bool mk_win_key_down(int key);
bool mk_win_has_dropped_files(void);
MkDroppedFiles mk_win_load_dropped_files(void);
void mk_win_unload_dropped_files(MkDroppedFiles *files);

/* Timing */
double mk_win_get_time(void);
float mk_win_get_frame_time(void);

/* On-screen frame drawing */
void mk_win_begin_frame(void);
void mk_win_end_frame(void);
const MkCanvas *mk_win_canvas(void);
/* True when the platform window retains the last presented frame across ticks (e.g. CALayer),
 * allowing renderer_frame_draw() to skip redundant redraws when the LED state is unchanged. */
bool mk_win_retains_frame(void);
/* Returns true once whenever the backing surface was resized or invalidated and must be redrawn. */
bool mk_win_take_surface_dirty(void);

/* Offscreen RGBA8 render target + CPU readback (used by --layer-shell). */
MkOffscreenTarget *mk_win_offscreen_create(int width, int height);
void mk_win_offscreen_destroy(MkOffscreenTarget *rt);
const MkCanvas *mk_win_offscreen_begin(MkOffscreenTarget *rt);
uint8_t *mk_win_offscreen_end_readback(MkOffscreenTarget *rt, int *out_w, int *out_h, bool *out_bottom_up);
void mk_win_offscreen_free_pixels(uint8_t *pixels);

#endif /* MARKEE_PLATFORM_WIN_H */
