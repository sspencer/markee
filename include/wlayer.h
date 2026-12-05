#ifndef MARKEE_WLAYER_H
#define MARKEE_WLAYER_H

/* A native Wayland layer-shell surface (zwlr_layer_shell_v1) for the GUI: the display
 * lives on the desktop layer, out of the tiling layout and window lists. libwayland-client
 * is loaded with dlopen, so there is no build dependency. The active rendering backend draws
 * into an offscreen surface and frames are copied into wl_shm buffers here. Linux only;
 * elsewhere wlayer_connect() returns NULL. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct MarkeeWLayer MarkeeWLayer;

enum {
    WLAYER_ANCHOR_TOP = 1,
    WLAYER_ANCHOR_BOTTOM = 2,
    WLAYER_ANCHOR_LEFT = 4,
    WLAYER_ANCHOR_RIGHT = 8
};

/* Layers, as in the protocol. */
enum { WLAYER_BACKGROUND = 0, WLAYER_BOTTOM = 1, WLAYER_TOP = 2, WLAYER_OVERLAY = 3 };

enum { WLAYER_BTN_LEFT = 0, WLAYER_BTN_RIGHT = 1, WLAYER_BTN_MIDDLE = 2 };

typedef struct {
    int logical_w, logical_h;  /* output size in surface (logical) coordinates */
    int physical_w_mm;
    int scale;
} WLayerOutputInfo;

/* Connect and check for the layer-shell global. NULL (with a reason in err) if unavailable. */
MarkeeWLayer *wlayer_connect(char *err, size_t err_size);

/* The first output's metrics, for sizing before the surface is mapped. */
WLayerOutputInfo wlayer_output_info(const MarkeeWLayer *wl);

/* Create the layer surface: size in logical coordinates, margins top/right/bottom/left. */
bool wlayer_create_surface(MarkeeWLayer *wl, int layer, int w, int h, uint32_t anchor, const int margin[4],
                           char *err, size_t err_size);

/* Read and dispatch pending events without blocking. False once the compositor closed the surface. */
bool wlayer_dispatch(MarkeeWLayer *wl);

/* The integer buffer scale the surface should be drawn at. */
int wlayer_scale(const MarkeeWLayer *wl);

void wlayer_set_size(MarkeeWLayer *wl, int w, int h);
void wlayer_set_layer(MarkeeWLayer *wl, int layer);
/* Clicks land only inside this rectangle (logical coordinates); the rest passes through. */
void wlayer_set_input_rect(MarkeeWLayer *wl, int x, int y, int w, int h);

/* Show a frame of premultiplied RGBA pixels (w x h buffer pixels, must be the logical size
 * times wlayer_scale()). bottom_up flips rows (OpenGL readback order). Skips unchanged frames
 * and frames while both buffers are still held by the compositor. */
void wlayer_present(MarkeeWLayer *wl, const uint8_t *rgba, int w, int h, bool bottom_up);

/* Pointer state in logical surface coordinates, updated by wlayer_dispatch(). */
bool wlayer_pointer(const MarkeeWLayer *wl, float *x, float *y);
bool wlayer_button_down(const MarkeeWLayer *wl, int button);
bool wlayer_button_pressed(const MarkeeWLayer *wl, int button);
bool wlayer_button_released(const MarkeeWLayer *wl, int button);

/* Keyboard state, in platform_win MK_KEY_* codes (from evdev key positions, so letters follow a US
 * layout). The surface gets keyboard focus when clicked (layer-shell v4 "on demand"). */
bool wlayer_key_down(const MarkeeWLayer *wl, int key);
bool wlayer_key_pressed(const MarkeeWLayer *wl, int key);

void wlayer_destroy(MarkeeWLayer *wl);

#endif
