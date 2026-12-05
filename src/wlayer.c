#define _GNU_SOURCE  /* memfd_create */

#include "platform_win.h"
#include "wlayer.h"

#if !defined(__linux__)

#include <stdio.h>

MarkeeWLayer *wlayer_connect(char *err, size_t err_size) {
    if (err && err_size) snprintf(err, err_size, "layer-shell is only available on Linux/Wayland");
    return NULL;
}
WLayerOutputInfo wlayer_output_info(const MarkeeWLayer *wl) {
    (void)wl;
    WLayerOutputInfo i = {0, 0, 0, 1};
    return i;
}
bool wlayer_create_surface(MarkeeWLayer *wl, int layer, int w, int h, uint32_t anchor, const int margin[4],
                           char *err, size_t err_size) {
    (void)wl; (void)layer; (void)w; (void)h; (void)anchor; (void)margin; (void)err; (void)err_size;
    return false;
}
bool wlayer_dispatch(MarkeeWLayer *wl) { (void)wl; return false; }
int wlayer_scale(const MarkeeWLayer *wl) { (void)wl; return 1; }
void wlayer_set_size(MarkeeWLayer *wl, int w, int h) { (void)wl; (void)w; (void)h; }
void wlayer_set_layer(MarkeeWLayer *wl, int layer) { (void)wl; (void)layer; }
void wlayer_set_input_rect(MarkeeWLayer *wl, int x, int y, int w, int h) {
    (void)wl; (void)x; (void)y; (void)w; (void)h;
}
void wlayer_present(MarkeeWLayer *wl, const uint8_t *rgba, int w, int h, bool bottom_up) {
    (void)wl; (void)rgba; (void)w; (void)h; (void)bottom_up;
}
bool wlayer_pointer(const MarkeeWLayer *wl, float *x, float *y) { (void)wl; (void)x; (void)y; return false; }
bool wlayer_button_down(const MarkeeWLayer *wl, int b) { (void)wl; (void)b; return false; }
bool wlayer_button_pressed(const MarkeeWLayer *wl, int b) { (void)wl; (void)b; return false; }
bool wlayer_button_released(const MarkeeWLayer *wl, int b) { (void)wl; (void)b; return false; }
bool wlayer_key_down(const MarkeeWLayer *wl, int k) { (void)wl; (void)k; return false; }
bool wlayer_key_pressed(const MarkeeWLayer *wl, int k) { (void)wl; (void)k; return false; }
void wlayer_destroy(MarkeeWLayer *wl) { (void)wl; }

#else

#include <dlfcn.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

/* ---- Minimal libwayland-client ABI ---- */

typedef struct MkWlInterface MkWlInterface;
typedef struct {
    const char *name;
    const char *signature;
    const MkWlInterface **types;
} MkWlMessage;
struct MkWlInterface {
    const char *name;
    int version;
    int method_count;
    const MkWlMessage *methods;
    int event_count;
    const MkWlMessage *events;
};

typedef struct wl_proxy_s wl_proxy;  /* opaque; wl_display is a wl_proxy too */
typedef int32_t wl_fixed;

#define MARSHAL_DESTROY 1u

static struct {
    void *lib;
    wl_proxy *(*display_connect)(const char *);
    void (*display_disconnect)(wl_proxy *);
    int (*display_roundtrip)(wl_proxy *);
    int (*display_dispatch_pending)(wl_proxy *);
    int (*display_flush)(wl_proxy *);
    int (*display_get_fd)(wl_proxy *);
    int (*display_prepare_read)(wl_proxy *);
    int (*display_read_events)(wl_proxy *);
    void (*display_cancel_read)(wl_proxy *);
    int (*display_get_error)(wl_proxy *);
    wl_proxy *(*proxy_marshal_flags)(wl_proxy *, uint32_t, const MkWlInterface *, uint32_t, uint32_t, ...);
    int (*proxy_add_listener)(wl_proxy *, void (**)(void), void *);
    void (*proxy_destroy)(wl_proxy *);
    uint32_t (*proxy_get_version)(wl_proxy *);
    const MkWlInterface *registry_if, *compositor_if, *surface_if, *region_if, *shm_if, *shm_pool_if,
        *buffer_if, *seat_if, *pointer_if, *keyboard_if, *output_if;
} W;

static bool load_sym(const char *name, void *out_ptr, size_t sz) {
    void *sym = dlsym(W.lib, name);
    if (!sym) return false;
    memcpy(out_ptr, &sym, sz);
    return true;
}

static bool load_iface(const char *name, const MkWlInterface **out) {
    *out = dlsym(W.lib, name);
    return *out != NULL;
}

#define SYM(field, name) ok = load_sym(name, &W.field, sizeof(W.field)) && ok

static bool wl_load(void) {
    if (W.lib) return true;
    W.lib = dlopen("libwayland-client.so.0", RTLD_LAZY | RTLD_LOCAL);
    if (!W.lib) return false;
    bool ok = true;
    SYM(display_connect, "wl_display_connect");
    SYM(display_disconnect, "wl_display_disconnect");
    SYM(display_roundtrip, "wl_display_roundtrip");
    SYM(display_dispatch_pending, "wl_display_dispatch_pending");
    SYM(display_flush, "wl_display_flush");
    SYM(display_get_fd, "wl_display_get_fd");
    SYM(display_prepare_read, "wl_display_prepare_read");
    SYM(display_read_events, "wl_display_read_events");
    SYM(display_cancel_read, "wl_display_cancel_read");
    SYM(display_get_error, "wl_display_get_error");
    SYM(proxy_marshal_flags, "wl_proxy_marshal_flags");  /* libwayland >= 1.20 */
    SYM(proxy_add_listener, "wl_proxy_add_listener");
    SYM(proxy_destroy, "wl_proxy_destroy");
    SYM(proxy_get_version, "wl_proxy_get_version");
    ok = load_iface("wl_registry_interface", &W.registry_if) && ok;
    ok = load_iface("wl_compositor_interface", &W.compositor_if) && ok;
    ok = load_iface("wl_surface_interface", &W.surface_if) && ok;
    ok = load_iface("wl_region_interface", &W.region_if) && ok;
    ok = load_iface("wl_shm_interface", &W.shm_if) && ok;
    ok = load_iface("wl_shm_pool_interface", &W.shm_pool_if) && ok;
    ok = load_iface("wl_buffer_interface", &W.buffer_if) && ok;
    ok = load_iface("wl_seat_interface", &W.seat_if) && ok;
    ok = load_iface("wl_pointer_interface", &W.pointer_if) && ok;
    ok = load_iface("wl_keyboard_interface", &W.keyboard_if) && ok;
    ok = load_iface("wl_output_interface", &W.output_if) && ok;
    if (!ok) {
        dlclose(W.lib);
        memset(&W, 0, sizeof(W));
    }
    return ok;
}

/* ---- Protocol tables not shipped by libwayland (normally wayland-scanner output) ---- */

static const MkWlInterface layer_surface_if;
static const MkWlInterface cursor_device_if;

/* Object-typed slots are filled in at run time from libwayland's exported interfaces. */
static const MkWlInterface *no_types[6];
static const MkWlInterface *get_layer_surface_types[5] = {&layer_surface_if, NULL, NULL, NULL, NULL};
static const MkWlInterface *cursor_get_pointer_types[2] = {&cursor_device_if, NULL};
static const MkWlInterface *cursor_get_tablet_types[2] = {&cursor_device_if, NULL};

static const MkWlMessage layer_shell_requests[] = {
    {"get_layer_surface", "no?ous", get_layer_surface_types},
    {"destroy", "3", no_types},
};
static const MkWlInterface layer_shell_if = {"zwlr_layer_shell_v1", 4, 2, layer_shell_requests, 0, NULL};

static const MkWlMessage layer_surface_requests[] = {
    {"set_size", "uu", no_types},
    {"set_anchor", "u", no_types},
    {"set_exclusive_zone", "i", no_types},
    {"set_margin", "iiii", no_types},
    {"set_keyboard_interactivity", "u", no_types},
    {"get_popup", "o", no_types},
    {"ack_configure", "u", no_types},
    {"destroy", "", no_types},
    {"set_layer", "2u", no_types},
};
static const MkWlMessage layer_surface_events[] = {
    {"configure", "uuu", no_types},
    {"closed", "", no_types},
};
static const MkWlInterface layer_surface_if = {"zwlr_layer_surface_v1", 4, 9, layer_surface_requests, 2,
                                               layer_surface_events};

static const MkWlMessage cursor_manager_requests[] = {
    {"destroy", "", no_types},
    {"get_pointer", "no", cursor_get_pointer_types},
    {"get_tablet_tool_v2", "no", cursor_get_tablet_types},
};
static const MkWlInterface cursor_manager_if = {"wp_cursor_shape_manager_v1", 1, 3, cursor_manager_requests, 0,
                                                NULL};
static const MkWlMessage cursor_device_requests[] = {
    {"destroy", "", no_types},
    {"set_shape", "uu", no_types},
};
static const MkWlInterface cursor_device_if = {"wp_cursor_shape_device_v1", 1, 2, cursor_device_requests, 0, NULL};

/* ---- State ---- */

#define MAX_OUTPUTS 8

typedef struct {
    wl_proxy *proxy;
    uint32_t name;
    int mode_w, mode_h, phys_w_mm, scale;
} Output;

typedef struct {
    wl_proxy *buffer;
    uint8_t *data;
    bool busy;
} Buffer;

struct MarkeeWLayer {
    wl_proxy *display, *registry, *compositor, *shm, *layer_shell, *seat, *pointer, *keyboard;
    wl_proxy *cursor_manager, *cursor_device;
    uint32_t compositor_version, layer_shell_version, seat_version;
    Output outputs[MAX_OUTPUTS];
    int output_count;

    wl_proxy *surface, *layer_surface;
    bool configured, closed, dirty;
    int width, height;  /* logical */
    int scale, preferred_scale;
    wl_proxy *entered_output;

    /* Double-buffered shm pool */
    int pool_fd;
    size_t pool_size;
    uint8_t *pool_data;
    wl_proxy *pool;
    Buffer buffers[2];
    int buf_w, buf_h;
    uint8_t *last_frame;
    size_t last_frame_size;

    /* Pointer */
    bool pointer_inside;
    float px, py;
    unsigned down, pressed, released;

    /* Keyboard, indexed by platform_win MK_KEY_* code */
    uint8_t key_down[512];
    uint8_t key_pressed[512];
};

/* ---- Listeners ---- */

static void registry_global(void *data, wl_proxy *reg, uint32_t name, const char *iface, uint32_t version) {
    MarkeeWLayer *wl = data;
    uint32_t v;
#define BIND(ifp, ver) W.proxy_marshal_flags(reg, 0, (ifp), (ver), 0, name, (ifp)->name, (uint32_t)(ver), NULL)
    if (strcmp(iface, "wl_compositor") == 0 && !wl->compositor) {
        v = version < 6 ? version : 6;
        wl->compositor = BIND(W.compositor_if, v);
        wl->compositor_version = v;
    } else if (strcmp(iface, "wl_shm") == 0 && !wl->shm) {
        wl->shm = BIND(W.shm_if, 1);
    } else if (strcmp(iface, "zwlr_layer_shell_v1") == 0 && !wl->layer_shell) {
        v = version < 4 ? version : 4;
        wl->layer_shell = BIND(&layer_shell_if, v);
        wl->layer_shell_version = v;
    } else if (strcmp(iface, "wl_seat") == 0 && !wl->seat) {
        v = version < 5 ? version : 5;
        wl->seat = BIND(W.seat_if, v);
        wl->seat_version = v;
    } else if (strcmp(iface, "wp_cursor_shape_manager_v1") == 0 && !wl->cursor_manager) {
        wl->cursor_manager = BIND(&cursor_manager_if, 1);
    } else if (strcmp(iface, "wl_output") == 0 && wl->output_count < MAX_OUTPUTS) {
        Output *o = &wl->outputs[wl->output_count++];
        memset(o, 0, sizeof(*o));
        o->name = name;
        o->scale = 1;
        o->proxy = BIND(W.output_if, version < 2 ? version : 2);
    }
#undef BIND
}

static void registry_global_remove(void *data, wl_proxy *reg, uint32_t name) {
    (void)data; (void)reg; (void)name;
}

static const struct {
    void (*global)(void *, wl_proxy *, uint32_t, const char *, uint32_t);
    void (*global_remove)(void *, wl_proxy *, uint32_t);
} registry_listener = {registry_global, registry_global_remove};

static Output *find_output(MarkeeWLayer *wl, wl_proxy *proxy) {
    for (int i = 0; i < wl->output_count; i++) {
        if (wl->outputs[i].proxy == proxy) return &wl->outputs[i];
    }
    return NULL;
}

static void output_geometry(void *data, wl_proxy *out, int32_t x, int32_t y, int32_t pw, int32_t ph, int32_t sub,
                            const char *make, const char *model, int32_t transform) {
    (void)x; (void)y; (void)ph; (void)sub; (void)make; (void)model; (void)transform;
    Output *o = find_output(data, out);
    if (o) o->phys_w_mm = pw;
}
static void output_mode(void *data, wl_proxy *out, uint32_t flags, int32_t w, int32_t h, int32_t refresh) {
    (void)refresh;
    Output *o = find_output(data, out);
    if (o && (flags & 1u)) {  /* current mode */
        o->mode_w = w;
        o->mode_h = h;
    }
}
static void output_done(void *data, wl_proxy *out) { (void)data; (void)out; }
static void output_scale(void *data, wl_proxy *out, int32_t factor) {
    Output *o = find_output(data, out);
    if (o && factor > 0) o->scale = factor;
}
static void output_name(void *data, wl_proxy *out, const char *s) { (void)data; (void)out; (void)s; }

static const struct {
    void (*geometry)(void *, wl_proxy *, int32_t, int32_t, int32_t, int32_t, int32_t, const char *, const char *,
                     int32_t);
    void (*mode)(void *, wl_proxy *, uint32_t, int32_t, int32_t, int32_t);
    void (*done)(void *, wl_proxy *);
    void (*scale)(void *, wl_proxy *, int32_t);
    void (*name)(void *, wl_proxy *, const char *);
    void (*description)(void *, wl_proxy *, const char *);
} output_listener = {output_geometry, output_mode, output_done, output_scale, output_name, output_name};

static int effective_scale(const MarkeeWLayer *wl) {
    if (wl->preferred_scale > 0) return wl->preferred_scale;
    for (int i = 0; i < wl->output_count; i++) {
        if (wl->outputs[i].proxy == wl->entered_output) return wl->outputs[i].scale;
    }
    return wl->output_count > 0 ? wl->outputs[0].scale : 1;
}

static void update_scale(MarkeeWLayer *wl) {
    int s = effective_scale(wl);
    if (s < 1) s = 1;
    if (s > 8) s = 8;
    if (s != wl->scale) {
        wl->scale = s;
        wl->dirty = true;
    }
}

static void surface_enter(void *data, wl_proxy *s, wl_proxy *output) {
    (void)s;
    MarkeeWLayer *wl = data;
    wl->entered_output = output;
    update_scale(wl);
}
static void surface_leave(void *data, wl_proxy *s, wl_proxy *output) {
    (void)data; (void)s; (void)output;
}
static void surface_preferred_scale(void *data, wl_proxy *s, int32_t factor) {
    (void)s;
    MarkeeWLayer *wl = data;
    wl->preferred_scale = factor;
    update_scale(wl);
}
static void surface_preferred_transform(void *data, wl_proxy *s, uint32_t t) {
    (void)data; (void)s; (void)t;
}

static const struct {
    void (*enter)(void *, wl_proxy *, wl_proxy *);
    void (*leave)(void *, wl_proxy *, wl_proxy *);
    void (*preferred_buffer_scale)(void *, wl_proxy *, int32_t);
    void (*preferred_buffer_transform)(void *, wl_proxy *, uint32_t);
} surface_listener = {surface_enter, surface_leave, surface_preferred_scale, surface_preferred_transform};

static void layer_configure(void *data, wl_proxy *ls, uint32_t serial, uint32_t w, uint32_t h) {
    (void)w; (void)h;  /* we never anchor opposite edges, so the compositor leaves the size to us */
    MarkeeWLayer *wl = data;
    W.proxy_marshal_flags(ls, 6, NULL, W.proxy_get_version(ls), 0, serial);  /* ack_configure */
    wl->configured = true;
    wl->dirty = true;
}
static void layer_closed(void *data, wl_proxy *ls) {
    (void)ls;
    ((MarkeeWLayer *)data)->closed = true;
}

static const struct {
    void (*configure)(void *, wl_proxy *, uint32_t, uint32_t, uint32_t);
    void (*closed)(void *, wl_proxy *);
} layer_listener = {layer_configure, layer_closed};

static void buffer_release(void *data, wl_proxy *buf) {
    (void)buf;
    ((Buffer *)data)->busy = false;
}

static const struct {
    void (*release)(void *, wl_proxy *);
} buffer_listener = {buffer_release};

static int button_index(uint32_t button) {
    switch (button) {
        case 0x110: return WLAYER_BTN_LEFT;   /* BTN_LEFT */
        case 0x111: return WLAYER_BTN_RIGHT;  /* BTN_RIGHT */
        case 0x112: return WLAYER_BTN_MIDDLE; /* BTN_MIDDLE */
        default: return -1;
    }
}

static void pointer_enter(void *data, wl_proxy *p, uint32_t serial, wl_proxy *surface, wl_fixed x, wl_fixed y) {
    (void)p;
    MarkeeWLayer *wl = data;
    if (surface != wl->surface) return;
    wl->pointer_inside = true;
    wl->px = (float)x / 256.0f;
    wl->py = (float)y / 256.0f;
    if (wl->cursor_device) {
        W.proxy_marshal_flags(wl->cursor_device, 1, NULL, 1, 0, serial, 1u);  /* set_shape(default) */
    }
}
static void pointer_leave(void *data, wl_proxy *p, uint32_t serial, wl_proxy *surface) {
    (void)p; (void)serial; (void)surface;
    MarkeeWLayer *wl = data;
    wl->pointer_inside = false;
    /* Buttons held while leaving would otherwise stay down. */
    wl->released |= wl->down;
    wl->down = 0;
}
static void pointer_motion(void *data, wl_proxy *p, uint32_t time, wl_fixed x, wl_fixed y) {
    (void)p; (void)time;
    MarkeeWLayer *wl = data;
    wl->px = (float)x / 256.0f;
    wl->py = (float)y / 256.0f;
}
static void pointer_button(void *data, wl_proxy *p, uint32_t serial, uint32_t time, uint32_t button,
                           uint32_t state) {
    (void)p; (void)serial; (void)time;
    MarkeeWLayer *wl = data;
    int i = button_index(button);
    if (i < 0) return;
    if (state == 1) {
        wl->down |= 1u << i;
        wl->pressed |= 1u << i;
    } else {
        wl->down &= ~(1u << i);
        wl->released |= 1u << i;
    }
}
static void pointer_axis(void *data, wl_proxy *p, uint32_t time, uint32_t axis, wl_fixed v) {
    (void)data; (void)p; (void)time; (void)axis; (void)v;
}
static void pointer_frame(void *data, wl_proxy *p) { (void)data; (void)p; }
static void pointer_axis_source(void *data, wl_proxy *p, uint32_t s) { (void)data; (void)p; (void)s; }
static void pointer_axis_stop(void *data, wl_proxy *p, uint32_t t, uint32_t a) {
    (void)data; (void)p; (void)t; (void)a;
}
static void pointer_axis_discrete(void *data, wl_proxy *p, uint32_t a, int32_t d) {
    (void)data; (void)p; (void)a; (void)d;
}

static const struct {
    void (*enter)(void *, wl_proxy *, uint32_t, wl_proxy *, wl_fixed, wl_fixed);
    void (*leave)(void *, wl_proxy *, uint32_t, wl_proxy *);
    void (*motion)(void *, wl_proxy *, uint32_t, wl_fixed, wl_fixed);
    void (*button)(void *, wl_proxy *, uint32_t, uint32_t, uint32_t, uint32_t);
    void (*axis)(void *, wl_proxy *, uint32_t, uint32_t, wl_fixed);
    void (*frame)(void *, wl_proxy *);
    void (*axis_source)(void *, wl_proxy *, uint32_t);
    void (*axis_stop)(void *, wl_proxy *, uint32_t, uint32_t);
    void (*axis_discrete)(void *, wl_proxy *, uint32_t, int32_t);
} pointer_listener = {pointer_enter, pointer_leave, pointer_motion, pointer_button, pointer_axis,
                      pointer_frame, pointer_axis_source, pointer_axis_stop, pointer_axis_discrete};

/* evdev key code -> platform_win MK_KEY_* code, for the keys markee's shortcuts use. */
static int evdev_to_mk_key(uint32_t code) {
    static const char row_q[] = "QWERTYUIOP", row_a[] = "ASDFGHJKL", row_z[] = "ZXCVBNM";
    if (code >= 2 && code <= 10) return '1' + (int)(code - 2);
    if (code == 11) return '0';
    if (code >= 16 && code <= 25) return row_q[code - 16];
    if (code >= 30 && code <= 38) return row_a[code - 30];
    if (code >= 44 && code <= 50) return row_z[code - 44];
    if (code >= 59 && code <= 68) return MK_KEY_F1 + (int)(code - 59);  /* F1..F10 */
    switch (code) {
        case 1: return MK_KEY_ESCAPE;
        case 12: return MK_KEY_MINUS;
        case 13: return MK_KEY_EQUAL;
        case 28: return MK_KEY_ENTER;
        case 57: return MK_KEY_SPACE;
        case 87: return MK_KEY_F11;
        case 88: return MK_KEY_F12;
        case 29: return MK_KEY_LEFT_CONTROL;
        case 97: return MK_KEY_RIGHT_CONTROL;
        case 42: return MK_KEY_LEFT_SHIFT;
        case 54: return MK_KEY_RIGHT_SHIFT;
        case 56: return MK_KEY_LEFT_ALT;
        case 100: return MK_KEY_RIGHT_ALT;
        case 125: return MK_KEY_LEFT_SUPER;
        case 126: return MK_KEY_RIGHT_SUPER;
        case 79: return MK_KEY_KP_1;
        case 80: return MK_KEY_KP_2;
        case 81: return MK_KEY_KP_3;
        case 74: return MK_KEY_KP_SUBTRACT;
        case 78: return MK_KEY_KP_ADD;
        case 96: return MK_KEY_KP_ENTER;
        default: return -1;
    }
}

static void keyboard_keymap(void *data, wl_proxy *kb, uint32_t format, int32_t fd, uint32_t size) {
    (void)data; (void)kb; (void)format; (void)size;
    close(fd);  /* raw evdev codes are enough for shortcuts; no xkb */
}
static void keyboard_enter(void *data, wl_proxy *kb, uint32_t serial, wl_proxy *surface, void *keys) {
    (void)data; (void)kb; (void)serial; (void)surface; (void)keys;
}
static void keyboard_leave(void *data, wl_proxy *kb, uint32_t serial, wl_proxy *surface) {
    (void)kb; (void)serial; (void)surface;
    MarkeeWLayer *wl = data;
    memset(wl->key_down, 0, sizeof(wl->key_down));
}
static void keyboard_key(void *data, wl_proxy *kb, uint32_t serial, uint32_t time, uint32_t key, uint32_t state) {
    (void)kb; (void)serial; (void)time;
    MarkeeWLayer *wl = data;
    int k = evdev_to_mk_key(key);
    if (k < 0 || k >= (int)sizeof(wl->key_down)) return;
    if (state == 1) {
        wl->key_down[k] = 1;
        wl->key_pressed[k] = 1;
    } else {
        wl->key_down[k] = 0;
    }
}
static void keyboard_modifiers(void *data, wl_proxy *kb, uint32_t serial, uint32_t dep, uint32_t lat, uint32_t lock,
                               uint32_t group) {
    (void)data; (void)kb; (void)serial; (void)dep; (void)lat; (void)lock; (void)group;
}
static void keyboard_repeat_info(void *data, wl_proxy *kb, int32_t rate, int32_t delay) {
    (void)data; (void)kb; (void)rate; (void)delay;
}

static const struct {
    void (*keymap)(void *, wl_proxy *, uint32_t, int32_t, uint32_t);
    void (*enter)(void *, wl_proxy *, uint32_t, wl_proxy *, void *);
    void (*leave)(void *, wl_proxy *, uint32_t, wl_proxy *);
    void (*key)(void *, wl_proxy *, uint32_t, uint32_t, uint32_t, uint32_t);
    void (*modifiers)(void *, wl_proxy *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
    void (*repeat_info)(void *, wl_proxy *, int32_t, int32_t);
} keyboard_listener = {keyboard_keymap, keyboard_enter, keyboard_leave, keyboard_key, keyboard_modifiers,
                       keyboard_repeat_info};

static void seat_capabilities(void *data, wl_proxy *seat, uint32_t caps) {
    MarkeeWLayer *wl = data;
    bool has_keyboard = (caps & 2u) != 0;
    if (has_keyboard && !wl->keyboard) {
        wl->keyboard = W.proxy_marshal_flags(seat, 1, W.keyboard_if, W.proxy_get_version(seat), 0, NULL);
        if (wl->keyboard) W.proxy_add_listener(wl->keyboard, (void (**)(void))&keyboard_listener, wl);
    } else if (!has_keyboard && wl->keyboard) {
        W.proxy_destroy(wl->keyboard);
        wl->keyboard = NULL;
        memset(wl->key_down, 0, sizeof(wl->key_down));
    }
    bool has_pointer = (caps & 1u) != 0;
    if (has_pointer && !wl->pointer) {
        wl->pointer = W.proxy_marshal_flags(seat, 0, W.pointer_if, W.proxy_get_version(seat), 0, NULL);
        if (wl->pointer) {
            W.proxy_add_listener(wl->pointer, (void (**)(void))&pointer_listener, wl);
            if (wl->cursor_manager) {
                wl->cursor_device = W.proxy_marshal_flags(wl->cursor_manager, 1, &cursor_device_if, 1, 0, NULL,
                                                          wl->pointer);
            }
        }
    } else if (!has_pointer && wl->pointer) {
        if (wl->cursor_device) {
            W.proxy_marshal_flags(wl->cursor_device, 0, NULL, 1, MARSHAL_DESTROY);
            wl->cursor_device = NULL;
        }
        W.proxy_destroy(wl->pointer);
        wl->pointer = NULL;
        wl->pointer_inside = false;
        wl->down = 0;
    }
}
static void seat_name(void *data, wl_proxy *seat, const char *name) { (void)data; (void)seat; (void)name; }

static const struct {
    void (*capabilities)(void *, wl_proxy *, uint32_t);
    void (*name)(void *, wl_proxy *, const char *);
} seat_listener = {seat_capabilities, seat_name};

/* ---- Public API ---- */

MarkeeWLayer *wlayer_connect(char *err, size_t err_size) {
    if (err && err_size) err[0] = '\0';
    if (!getenv("WAYLAND_DISPLAY") && !getenv("WAYLAND_SOCKET")) {
        if (err) snprintf(err, err_size, "not a Wayland session (WAYLAND_DISPLAY is unset)");
        return NULL;
    }
    if (!wl_load()) {
        if (err) snprintf(err, err_size, "could not load libwayland-client.so.0");
        return NULL;
    }
    no_types[0] = NULL;
    get_layer_surface_types[1] = W.surface_if;
    get_layer_surface_types[2] = W.output_if;
    cursor_get_pointer_types[1] = W.pointer_if;

    MarkeeWLayer *wl = calloc(1, sizeof(*wl));
    if (!wl) return NULL;
    wl->pool_fd = -1;
    wl->scale = 1;
    wl->display = W.display_connect(NULL);
    if (!wl->display) {
        if (err) snprintf(err, err_size, "could not connect to the Wayland compositor");
        free(wl);
        return NULL;
    }
    wl->registry = W.proxy_marshal_flags(wl->display, 1, W.registry_if, W.proxy_get_version(wl->display), 0, NULL);
    W.proxy_add_listener(wl->registry, (void (**)(void))&registry_listener, wl);
    W.display_roundtrip(wl->display);
    for (int i = 0; i < wl->output_count; i++) {
        W.proxy_add_listener(wl->outputs[i].proxy, (void (**)(void))&output_listener, wl);
    }
    if (wl->seat) W.proxy_add_listener(wl->seat, (void (**)(void))&seat_listener, wl);
    W.display_roundtrip(wl->display);

    if (!wl->compositor || !wl->shm || !wl->layer_shell) {
        if (err) {
            snprintf(err, err_size, "the compositor does not support %s",
                     !wl->layer_shell ? "zwlr_layer_shell_v1 (wlr layer-shell)" : "wl_compositor/wl_shm");
        }
        wlayer_destroy(wl);
        return NULL;
    }
    update_scale(wl);
    return wl;
}

WLayerOutputInfo wlayer_output_info(const MarkeeWLayer *wl) {
    WLayerOutputInfo info = {0, 0, 0, 1};
    if (!wl || wl->output_count == 0) return info;
    const Output *o = &wl->outputs[0];
    info.scale = o->scale > 0 ? o->scale : 1;
    info.logical_w = o->mode_w / info.scale;
    info.logical_h = o->mode_h / info.scale;
    info.physical_w_mm = o->phys_w_mm;
    return info;
}

static void apply_input_region(MarkeeWLayer *wl, int x, int y, int w, int h) {
    wl_proxy *region = W.proxy_marshal_flags(wl->compositor, 1, W.region_if, wl->compositor_version, 0, NULL);
    if (!region) return;
    W.proxy_marshal_flags(region, 1, NULL, 1, 0, x, y, w, h);              /* add */
    W.proxy_marshal_flags(wl->surface, 5, NULL, wl->compositor_version, 0, region);  /* set_input_region */
    W.proxy_marshal_flags(region, 0, NULL, 1, MARSHAL_DESTROY);
}

bool wlayer_create_surface(MarkeeWLayer *wl, int layer, int w, int h, uint32_t anchor, const int margin[4],
                           char *err, size_t err_size) {
    if (!wl || wl->surface) return false;
    wl->surface = W.proxy_marshal_flags(wl->compositor, 0, W.surface_if, wl->compositor_version, 0, NULL);
    if (!wl->surface) {
        if (err) snprintf(err, err_size, "wl_compositor.create_surface failed");
        return false;
    }
    W.proxy_add_listener(wl->surface, (void (**)(void))&surface_listener, wl);
    wl->layer_surface = W.proxy_marshal_flags(wl->layer_shell, 0, &layer_surface_if, wl->layer_shell_version, 0,
                                              NULL, wl->surface, NULL, (uint32_t)layer, "markee");
    if (!wl->layer_surface) {
        if (err) snprintf(err, err_size, "get_layer_surface failed");
        return false;
    }
    W.proxy_add_listener(wl->layer_surface, (void (**)(void))&layer_listener, wl);
    uint32_t v = wl->layer_shell_version;
    wl->width = w;
    wl->height = h;
    W.proxy_marshal_flags(wl->layer_surface, 0, NULL, v, 0, (uint32_t)w, (uint32_t)h);   /* set_size */
    W.proxy_marshal_flags(wl->layer_surface, 1, NULL, v, 0, anchor);                      /* set_anchor */
    W.proxy_marshal_flags(wl->layer_surface, 2, NULL, v, 0, 0);                           /* exclusive_zone */
    W.proxy_marshal_flags(wl->layer_surface, 3, NULL, v, 0, margin[0], margin[1], margin[2], margin[3]);
    /* Keyboard focus when clicked ("on demand", v4); older compositors get none. */
    W.proxy_marshal_flags(wl->layer_surface, 4, NULL, v, 0, v >= 4 ? 2u : 0u);
    W.proxy_marshal_flags(wl->surface, 6, NULL, wl->compositor_version, 0);              /* commit */
    W.display_roundtrip(wl->display);
    if (wl->closed || !wl->configured) {
        if (err) snprintf(err, err_size, "the compositor did not configure the layer surface");
        return false;
    }
    return true;
}

bool wlayer_dispatch(MarkeeWLayer *wl) {
    if (!wl) return false;
    wl->pressed = 0;
    wl->released = 0;
    memset(wl->key_pressed, 0, sizeof(wl->key_pressed));
    while (W.display_prepare_read(wl->display) != 0) {
        if (W.display_dispatch_pending(wl->display) < 0) break;
    }
    W.display_flush(wl->display);
    struct pollfd pfd = {W.display_get_fd(wl->display), POLLIN, 0};
    if (poll(&pfd, 1, 0) > 0) {
        W.display_read_events(wl->display);
    } else {
        W.display_cancel_read(wl->display);
    }
    W.display_dispatch_pending(wl->display);
    if (W.display_get_error(wl->display) != 0) wl->closed = true;
    return !wl->closed;
}

int wlayer_scale(const MarkeeWLayer *wl) {
    return wl ? wl->scale : 1;
}

void wlayer_set_size(MarkeeWLayer *wl, int w, int h) {
    if (!wl || !wl->layer_surface || (w == wl->width && h == wl->height)) return;
    wl->width = w;
    wl->height = h;
    W.proxy_marshal_flags(wl->layer_surface, 0, NULL, wl->layer_shell_version, 0, (uint32_t)w, (uint32_t)h);
    wl->dirty = true;
}

void wlayer_set_layer(MarkeeWLayer *wl, int layer) {
    if (!wl || !wl->layer_surface || wl->layer_shell_version < 2) return;
    W.proxy_marshal_flags(wl->layer_surface, 8, NULL, wl->layer_shell_version, 0, (uint32_t)layer);
    W.proxy_marshal_flags(wl->surface, 6, NULL, wl->compositor_version, 0);
    W.display_flush(wl->display);
}

void wlayer_set_input_rect(MarkeeWLayer *wl, int x, int y, int w, int h) {
    if (!wl || !wl->surface) return;
    apply_input_region(wl, x, y, w, h);
    wl->dirty = true;
}

static void free_buffers(MarkeeWLayer *wl) {
    for (int i = 0; i < 2; i++) {
        if (wl->buffers[i].buffer) W.proxy_marshal_flags(wl->buffers[i].buffer, 0, NULL, 1, MARSHAL_DESTROY);
        wl->buffers[i].buffer = NULL;
        wl->buffers[i].busy = false;
    }
    if (wl->pool) W.proxy_marshal_flags(wl->pool, 1, NULL, 1, MARSHAL_DESTROY);
    wl->pool = NULL;
    if (wl->pool_data) munmap(wl->pool_data, wl->pool_size);
    wl->pool_data = NULL;
    if (wl->pool_fd >= 0) close(wl->pool_fd);
    wl->pool_fd = -1;
    wl->buf_w = wl->buf_h = 0;
}

static bool alloc_buffers(MarkeeWLayer *wl, int w, int h) {
    free_buffers(wl);
    size_t stride = (size_t)w * 4, one = stride * (size_t)h;
    wl->pool_size = one * 2;
    wl->pool_fd = memfd_create("markee-wl-shm", MFD_CLOEXEC);
    if (wl->pool_fd < 0 || ftruncate(wl->pool_fd, (off_t)wl->pool_size) != 0) return false;
    wl->pool_data = mmap(NULL, wl->pool_size, PROT_READ | PROT_WRITE, MAP_SHARED, wl->pool_fd, 0);
    if (wl->pool_data == MAP_FAILED) {
        wl->pool_data = NULL;
        return false;
    }
    wl->pool = W.proxy_marshal_flags(wl->shm, 0, W.shm_pool_if, 1, 0, NULL, wl->pool_fd, (int32_t)wl->pool_size);
    if (!wl->pool) return false;
    for (int i = 0; i < 2; i++) {
        Buffer *b = &wl->buffers[i];
        b->buffer = W.proxy_marshal_flags(wl->pool, 0, W.buffer_if, 1, 0, NULL, (int32_t)(one * (size_t)i), w, h,
                                          (int32_t)stride, 0u /* ARGB8888 */);
        b->data = wl->pool_data + one * (size_t)i;
        b->busy = false;
        if (b->buffer) W.proxy_add_listener(b->buffer, (void (**)(void))&buffer_listener, b);
    }
    wl->buf_w = w;
    wl->buf_h = h;
    return true;
}

void wlayer_present(MarkeeWLayer *wl, const uint8_t *rgba, int w, int h, bool bottom_up) {
    if (!wl || !wl->surface || !wl->configured || !rgba || w <= 0 || h <= 0) return;
    size_t size = (size_t)w * (size_t)h * 4;
    if (!wl->dirty && wl->last_frame && wl->last_frame_size == size && memcmp(wl->last_frame, rgba, size) == 0) {
        return;  /* nothing changed: let the compositor idle */
    }
    if (w != wl->buf_w || h != wl->buf_h) {
        if (!alloc_buffers(wl, w, h)) return;
    }
    Buffer *b = !wl->buffers[0].busy ? &wl->buffers[0] : !wl->buffers[1].busy ? &wl->buffers[1] : NULL;
    if (!b || !b->buffer) return;

    for (int y = 0; y < h; y++) {
        const uint8_t *src = rgba + (size_t)(bottom_up ? h - 1 - y : y) * (size_t)w * 4;
        uint8_t *dst = b->data + (size_t)y * (size_t)w * 4;
        for (int x = 0; x < w; x++) {
            uint8_t r = src[0], g = src[1], bl = src[2], a = src[3];
            /* Premultiplied ARGB8888 in little-endian byte order is B, G, R, A. */
            dst[0] = bl < a ? bl : a;
            dst[1] = g < a ? g : a;
            dst[2] = r < a ? r : a;
            dst[3] = a;
            src += 4;
            dst += 4;
        }
    }
    uint32_t cv = wl->compositor_version;
    if (cv >= 3) W.proxy_marshal_flags(wl->surface, 8, NULL, cv, 0, wl->scale);  /* set_buffer_scale */
    W.proxy_marshal_flags(wl->surface, 1, NULL, cv, 0, b->buffer, 0, 0);          /* attach */
    if (cv >= 4) {
        W.proxy_marshal_flags(wl->surface, 9, NULL, cv, 0, 0, 0, w, h);           /* damage_buffer */
    } else {
        W.proxy_marshal_flags(wl->surface, 2, NULL, cv, 0, 0, 0, wl->width, wl->height);
    }
    W.proxy_marshal_flags(wl->surface, 6, NULL, cv, 0);                           /* commit */
    W.display_flush(wl->display);
    b->busy = true;
    wl->dirty = false;

    if (wl->last_frame_size != size) {
        free(wl->last_frame);
        wl->last_frame = malloc(size);
        wl->last_frame_size = wl->last_frame ? size : 0;
    }
    if (wl->last_frame) memcpy(wl->last_frame, rgba, size);
}

bool wlayer_pointer(const MarkeeWLayer *wl, float *x, float *y) {
    if (!wl) return false;
    if (x) *x = wl->pointer_inside ? wl->px : -1.0f;
    if (y) *y = wl->pointer_inside ? wl->py : -1.0f;
    return wl->pointer_inside;
}

bool wlayer_button_down(const MarkeeWLayer *wl, int button) {
    return wl && button >= 0 && button < 3 && (wl->down & (1u << button));
}
bool wlayer_button_pressed(const MarkeeWLayer *wl, int button) {
    return wl && button >= 0 && button < 3 && (wl->pressed & (1u << button));
}
bool wlayer_button_released(const MarkeeWLayer *wl, int button) {
    return wl && button >= 0 && button < 3 && (wl->released & (1u << button));
}

bool wlayer_key_down(const MarkeeWLayer *wl, int key) {
    return wl && key >= 0 && key < (int)sizeof(wl->key_down) && wl->key_down[key];
}
bool wlayer_key_pressed(const MarkeeWLayer *wl, int key) {
    return wl && key >= 0 && key < (int)sizeof(wl->key_pressed) && wl->key_pressed[key];
}

void wlayer_destroy(MarkeeWLayer *wl) {
    if (!wl) return;
    free_buffers(wl);
    free(wl->last_frame);
    if (wl->cursor_device) W.proxy_marshal_flags(wl->cursor_device, 0, NULL, 1, MARSHAL_DESTROY);
    if (wl->cursor_manager) W.proxy_marshal_flags(wl->cursor_manager, 0, NULL, 1, MARSHAL_DESTROY);
    if (wl->pointer) W.proxy_destroy(wl->pointer);
    if (wl->keyboard) W.proxy_destroy(wl->keyboard);
    if (wl->layer_surface) W.proxy_marshal_flags(wl->layer_surface, 7, NULL, 1, MARSHAL_DESTROY);
    if (wl->surface) W.proxy_marshal_flags(wl->surface, 0, NULL, 1, MARSHAL_DESTROY);
    for (int i = 0; i < wl->output_count; i++) {
        if (wl->outputs[i].proxy) W.proxy_destroy(wl->outputs[i].proxy);
    }
    if (wl->seat) W.proxy_destroy(wl->seat);
    if (wl->layer_shell) W.proxy_destroy(wl->layer_shell);
    if (wl->shm) W.proxy_destroy(wl->shm);
    if (wl->compositor) W.proxy_destroy(wl->compositor);
    if (wl->registry) W.proxy_destroy(wl->registry);
    if (wl->display) {
        W.display_flush(wl->display);
        W.display_disconnect(wl->display);
    }
    free(wl);
}

#endif /* __linux__ */
