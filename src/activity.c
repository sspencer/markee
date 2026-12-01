#define _POSIX_C_SOURCE 200809L

#include "activity.h"

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#if defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/pwr_mgt/IOPMLib.h>
#elif defined(__linux__)
#include <dlfcn.h>
#endif

/* --------------------------------------------------------------------------
 * Native OS backends (created, pulsed, and destroyed exclusively on the
 * worker thread so the 60 Hz GUI loop is never blocked and no OS handle is
 * touched from multiple threads).
 * -------------------------------------------------------------------------- */

#if defined(__APPLE__)

typedef struct {
    IOPMAssertionID assertion_id;
} MarkeeOsActivity;

static void os_activity_init(MarkeeOsActivity *os) {
    memset(os, 0, sizeof(*os));
    os->assertion_id = kIOPMNullAssertionID;
}

static void os_activity_pulse(MarkeeOsActivity *os) {
    if (!os) return;
    (void)IOPMAssertionDeclareUserActivity(CFSTR("markee draw activity"),
                                           kIOPMUserActiveLocal,
                                           &os->assertion_id);
}

static void os_activity_cleanup(MarkeeOsActivity *os) {
    if (!os) return;
    if (os->assertion_id != kIOPMNullAssertionID) {
        (void)IOPMAssertionRelease(os->assertion_id);
        os->assertion_id = kIOPMNullAssertionID;
    }
}

#elif defined(__linux__)

/* ISO C11 -Wpedantic-safe dlsym loader (avoids direct void* -> fn ptr cast). */
static bool load_sym(void *lib, const char *name, void *out_ptr, size_t sz) {
    void *sym = dlsym(lib, name);
    if (!sym) return false;
    memcpy(out_ptr, &sym, sz);
    return true;
}

/* ---- Minimal Wayland client ABI (loaded via dlopen("libwayland-client.so.0")) ---- */

struct mk_wl_display;
struct mk_wl_proxy;

struct mk_wl_interface;

struct mk_wl_message {
    const char *name;
    const char *signature;
    const struct mk_wl_interface **types;
};

struct mk_wl_interface {
    const char *name;
    int version;
    int method_count;
    const struct mk_wl_message *methods;
    int event_count;
    const struct mk_wl_message *events;
};

struct mk_wl_registry_listener {
    void (*global)(void *data, struct mk_wl_proxy *registry,
                   uint32_t name, const char *interface, uint32_t version);
    void (*global_remove)(void *data, struct mk_wl_proxy *registry,
                          uint32_t name);
};

typedef struct mk_wl_display *(*fn_wl_display_connect)(const char *name);
typedef void (*fn_wl_display_disconnect)(struct mk_wl_display *display);
typedef int (*fn_wl_display_roundtrip)(struct mk_wl_display *display);
typedef int (*fn_wl_display_get_error)(struct mk_wl_display *display);
typedef int (*fn_wl_proxy_add_listener)(struct mk_wl_proxy *proxy,
                                        void (**implementation)(void),
                                        void *data);
typedef void (*fn_wl_proxy_marshal)(struct mk_wl_proxy *p, uint32_t opcode, ...);
typedef struct mk_wl_proxy *(*fn_wl_proxy_marshal_constructor)(
    struct mk_wl_proxy *proxy, uint32_t opcode,
    const struct mk_wl_interface *interface, ...);
typedef struct mk_wl_proxy *(*fn_wl_proxy_marshal_constructor_versioned)(
    struct mk_wl_proxy *proxy, uint32_t opcode,
    const struct mk_wl_interface *interface, uint32_t version, ...);
typedef void (*fn_wl_proxy_destroy)(struct mk_wl_proxy *proxy);

typedef struct {
    void *lib;
    bool lib_tried;
    fn_wl_display_connect display_connect;
    fn_wl_display_disconnect display_disconnect;
    fn_wl_display_roundtrip display_roundtrip;
    fn_wl_display_get_error display_get_error;
    fn_wl_proxy_add_listener proxy_add_listener;
    fn_wl_proxy_marshal proxy_marshal;
    fn_wl_proxy_marshal_constructor proxy_marshal_constructor;
    fn_wl_proxy_marshal_constructor_versioned proxy_marshal_constructor_versioned;
    fn_wl_proxy_destroy proxy_destroy;
    const struct mk_wl_interface *registry_iface;
    const struct mk_wl_interface *compositor_iface;
    const struct mk_wl_interface *surface_iface;

    /* idle-inhibit-unstable-v1 protocol descriptors wired to runtime wl_surface_interface */
    const struct mk_wl_interface *inhibit_types[2];
    struct mk_wl_message inhibit_mgr_requests[2];
    struct mk_wl_message inhibitor_requests[1];
    struct mk_wl_interface inhibit_mgr_iface;
    struct mk_wl_interface inhibitor_iface;

    struct mk_wl_display *display;
    struct mk_wl_proxy *registry;
    struct mk_wl_proxy *compositor;
    struct mk_wl_proxy *inhibit_mgr;
    struct mk_wl_proxy *surface;
} MarkeeWaylandState;

static void wl_on_global(void *data, struct mk_wl_proxy *registry,
                         uint32_t name, const char *interface, uint32_t version) {
    MarkeeWaylandState *wl = (MarkeeWaylandState *)data;
    if (!wl || !interface) return;
    (void)version;
    if (!wl->compositor && strcmp(interface, "wl_compositor") == 0) {
        wl->compositor = wl->proxy_marshal_constructor_versioned(
            registry, 0 /* WL_REGISTRY_BIND */, wl->compositor_iface, 1,
            name, wl->compositor_iface->name, (uint32_t)1, NULL);
    } else if (!wl->inhibit_mgr && strcmp(interface, "zwp_idle_inhibit_manager_v1") == 0) {
        wl->inhibit_mgr = wl->proxy_marshal_constructor_versioned(
            registry, 0 /* WL_REGISTRY_BIND */, &wl->inhibit_mgr_iface, 1,
            name, wl->inhibit_mgr_iface.name, (uint32_t)1, NULL);
    }
}

static void wl_on_global_remove(void *data, struct mk_wl_proxy *registry, uint32_t name) {
    (void)data;
    (void)registry;
    (void)name;
}

static const struct mk_wl_registry_listener g_wl_registry_listener = {
    .global = wl_on_global,
    .global_remove = wl_on_global_remove
};

static bool wl_load_lib(MarkeeWaylandState *wl) {
    if (wl->lib) return true;
    if (wl->lib_tried) return false;
    wl->lib_tried = true;

    wl->lib = dlopen("libwayland-client.so.0", RTLD_LAZY | RTLD_LOCAL);
    if (!wl->lib) return false;

    bool ok =
        load_sym(wl->lib, "wl_display_connect", &wl->display_connect, sizeof(wl->display_connect)) &&
        load_sym(wl->lib, "wl_display_disconnect", &wl->display_disconnect, sizeof(wl->display_disconnect)) &&
        load_sym(wl->lib, "wl_display_roundtrip", &wl->display_roundtrip, sizeof(wl->display_roundtrip)) &&
        load_sym(wl->lib, "wl_display_get_error", &wl->display_get_error, sizeof(wl->display_get_error)) &&
        load_sym(wl->lib, "wl_proxy_add_listener", &wl->proxy_add_listener, sizeof(wl->proxy_add_listener)) &&
        load_sym(wl->lib, "wl_proxy_marshal", &wl->proxy_marshal, sizeof(wl->proxy_marshal)) &&
        load_sym(wl->lib, "wl_proxy_marshal_constructor", &wl->proxy_marshal_constructor, sizeof(wl->proxy_marshal_constructor)) &&
        load_sym(wl->lib, "wl_proxy_marshal_constructor_versioned", &wl->proxy_marshal_constructor_versioned, sizeof(wl->proxy_marshal_constructor_versioned)) &&
        load_sym(wl->lib, "wl_proxy_destroy", &wl->proxy_destroy, sizeof(wl->proxy_destroy)) &&
        load_sym(wl->lib, "wl_registry_interface", &wl->registry_iface, sizeof(wl->registry_iface)) &&
        load_sym(wl->lib, "wl_compositor_interface", &wl->compositor_iface, sizeof(wl->compositor_iface)) &&
        load_sym(wl->lib, "wl_surface_interface", &wl->surface_iface, sizeof(wl->surface_iface));

    if (!ok) {
        dlclose(wl->lib);
        wl->lib = NULL;
        return false;
    }

    wl->inhibit_types[0] = &wl->inhibitor_iface;
    wl->inhibit_types[1] = wl->surface_iface;

    wl->inhibit_mgr_requests[0].name = "destroy";
    wl->inhibit_mgr_requests[0].signature = "";
    wl->inhibit_mgr_requests[0].types = wl->inhibit_types;
    wl->inhibit_mgr_requests[1].name = "create_inhibitor";
    wl->inhibit_mgr_requests[1].signature = "no";
    wl->inhibit_mgr_requests[1].types = wl->inhibit_types;

    wl->inhibit_mgr_iface.name = "zwp_idle_inhibit_manager_v1";
    wl->inhibit_mgr_iface.version = 1;
    wl->inhibit_mgr_iface.method_count = 2;
    wl->inhibit_mgr_iface.methods = wl->inhibit_mgr_requests;
    wl->inhibit_mgr_iface.event_count = 0;
    wl->inhibit_mgr_iface.events = NULL;

    wl->inhibitor_requests[0].name = "destroy";
    wl->inhibitor_requests[0].signature = "";
    wl->inhibitor_requests[0].types = wl->inhibit_types;

    wl->inhibitor_iface.name = "zwp_idle_inhibitor_v1";
    wl->inhibitor_iface.version = 1;
    wl->inhibitor_iface.method_count = 1;
    wl->inhibitor_iface.methods = wl->inhibitor_requests;
    wl->inhibitor_iface.event_count = 0;
    wl->inhibitor_iface.events = NULL;

    return true;
}

static void wl_disconnect_state(MarkeeWaylandState *wl) {
    if (!wl || !wl->lib) return;
    if (wl->surface) {
        wl->proxy_marshal(wl->surface, 0 /* WL_SURFACE_DESTROY */);
        wl->proxy_destroy(wl->surface);
        wl->surface = NULL;
    }
    if (wl->inhibit_mgr) {
        wl->proxy_marshal(wl->inhibit_mgr, 0 /* DESTROY */);
        wl->proxy_destroy(wl->inhibit_mgr);
        wl->inhibit_mgr = NULL;
    }
    if (wl->compositor) {
        wl->proxy_destroy(wl->compositor);
        wl->compositor = NULL;
    }
    if (wl->registry) {
        wl->proxy_destroy(wl->registry);
        wl->registry = NULL;
    }
    if (wl->display) {
        wl->display_disconnect(wl->display);
        wl->display = NULL;
    }
}

static bool wl_ensure_connected(MarkeeWaylandState *wl) {
    const char *env = getenv("WAYLAND_DISPLAY");
    if (!env || !*env) return false;
    if (!wl_load_lib(wl)) return false;

    if (wl->display && wl->display_get_error(wl->display) != 0) {
        wl_disconnect_state(wl);
    }
    if (wl->display) {
        return wl->surface != NULL && wl->inhibit_mgr != NULL;
    }

    wl->display = wl->display_connect(NULL);
    if (!wl->display) return false;

    wl->registry = wl->proxy_marshal_constructor(
        (struct mk_wl_proxy *)wl->display, 1 /* WL_DISPLAY_GET_REGISTRY */,
        wl->registry_iface, NULL);
    if (!wl->registry) {
        wl_disconnect_state(wl);
        return false;
    }

    /* Wayland's add_listener takes void (**)(void) pointing to the listener struct. */
    void (**listener_fns)(void) = NULL;
    const void *listener_ptr = &g_wl_registry_listener;
    memcpy(&listener_fns, &listener_ptr, sizeof(listener_fns));
    wl->proxy_add_listener(wl->registry, listener_fns, wl);

    if (wl->display_roundtrip(wl->display) < 0 || !wl->compositor || !wl->inhibit_mgr) {
        wl_disconnect_state(wl);
        return false;
    }

    wl->surface = wl->proxy_marshal_constructor(
        wl->compositor, 0 /* WL_COMPOSITOR_CREATE_SURFACE */, wl->surface_iface, NULL);
    if (!wl->surface || wl->display_roundtrip(wl->display) < 0) {
        wl_disconnect_state(wl);
        return false;
    }

    return true;
}

/* Briefly toggle a zwp_idle_inhibitor_v1 on a bare surface. On compositors like
 * Hyprland (ext-idle-notify-v1) and wlroots/Sway, transitioning idle inhibition
 * true -> false wakes any active idle notification and restarts idle timers from 0
 * without leaving a permanent sleep/screensaver lock behind. */
static void wl_pulse(MarkeeWaylandState *wl) {
    if (!wl_ensure_connected(wl)) return;
    struct mk_wl_proxy *inhibitor = wl->proxy_marshal_constructor(
        wl->inhibit_mgr, 1 /* CREATE_INHIBITOR */, &wl->inhibitor_iface, NULL, wl->surface);
    if (!inhibitor) {
        wl_disconnect_state(wl);
        return;
    }
    if (wl->display_roundtrip(wl->display) < 0) {
        wl->proxy_destroy(inhibitor);
        wl_disconnect_state(wl);
        return;
    }
    wl->proxy_marshal(inhibitor, 0 /* DESTROY */);
    wl->proxy_destroy(inhibitor);
    if (wl->display_roundtrip(wl->display) < 0) {
        wl_disconnect_state(wl);
    }
}

static void wl_cleanup(MarkeeWaylandState *wl) {
    wl_disconnect_state(wl);
    if (wl->lib) {
        dlclose(wl->lib);
        wl->lib = NULL;
    }
}

/* ---- Minimal libdbus-1 ABI (loaded via dlopen("libdbus-1.so.3")) ---- */

typedef uint32_t mk_dbus_bool_t;
struct mk_dbus_connection;
struct mk_dbus_message;

struct mk_dbus_error {
    const char *name;
    const char *message;
    unsigned int dummy1 : 1;
    unsigned int dummy2 : 1;
    unsigned int dummy3 : 1;
    unsigned int dummy4 : 1;
    unsigned int dummy5 : 1;
    void *padding1;
};

typedef void (*fn_dbus_error_init)(struct mk_dbus_error *error);
typedef void (*fn_dbus_error_free)(struct mk_dbus_error *error);
typedef struct mk_dbus_connection *(*fn_dbus_bus_get_private)(int type, struct mk_dbus_error *error);
typedef void (*fn_dbus_connection_set_exit_on_disconnect)(struct mk_dbus_connection *conn, mk_dbus_bool_t exit_on_disconnect);
typedef mk_dbus_bool_t (*fn_dbus_connection_get_is_connected)(struct mk_dbus_connection *conn);
typedef mk_dbus_bool_t (*fn_dbus_connection_send)(struct mk_dbus_connection *conn, struct mk_dbus_message *msg, uint32_t *serial);
typedef void (*fn_dbus_connection_flush)(struct mk_dbus_connection *conn);
typedef void (*fn_dbus_connection_close)(struct mk_dbus_connection *conn);
typedef void (*fn_dbus_connection_unref)(struct mk_dbus_connection *conn);
typedef struct mk_dbus_message *(*fn_dbus_message_new_method_call)(const char *dest, const char *path, const char *iface, const char *method);
typedef void (*fn_dbus_message_set_no_reply)(struct mk_dbus_message *msg, mk_dbus_bool_t no_reply);
typedef void (*fn_dbus_message_unref)(struct mk_dbus_message *msg);

typedef struct {
    void *lib;
    bool lib_tried;
    fn_dbus_error_init error_init;
    fn_dbus_error_free error_free;
    fn_dbus_bus_get_private bus_get_private;
    fn_dbus_connection_set_exit_on_disconnect set_exit_on_disconnect;
    fn_dbus_connection_get_is_connected get_is_connected;
    fn_dbus_connection_send send;
    fn_dbus_connection_flush flush;
    fn_dbus_connection_close close;
    fn_dbus_connection_unref unref;
    fn_dbus_message_new_method_call new_method_call;
    fn_dbus_message_set_no_reply set_no_reply;
    fn_dbus_message_unref message_unref;

    struct mk_dbus_connection *conn;
} MarkeeDbusState;

static bool dbus_load_lib(MarkeeDbusState *db) {
    if (db->lib) return true;
    if (db->lib_tried) return false;
    db->lib_tried = true;

    db->lib = dlopen("libdbus-1.so.3", RTLD_LAZY | RTLD_LOCAL);
    if (!db->lib) return false;

    bool ok =
        load_sym(db->lib, "dbus_error_init", &db->error_init, sizeof(db->error_init)) &&
        load_sym(db->lib, "dbus_error_free", &db->error_free, sizeof(db->error_free)) &&
        load_sym(db->lib, "dbus_bus_get_private", &db->bus_get_private, sizeof(db->bus_get_private)) &&
        load_sym(db->lib, "dbus_connection_set_exit_on_disconnect", &db->set_exit_on_disconnect, sizeof(db->set_exit_on_disconnect)) &&
        load_sym(db->lib, "dbus_connection_get_is_connected", &db->get_is_connected, sizeof(db->get_is_connected)) &&
        load_sym(db->lib, "dbus_connection_send", &db->send, sizeof(db->send)) &&
        load_sym(db->lib, "dbus_connection_flush", &db->flush, sizeof(db->flush)) &&
        load_sym(db->lib, "dbus_connection_close", &db->close, sizeof(db->close)) &&
        load_sym(db->lib, "dbus_connection_unref", &db->unref, sizeof(db->unref)) &&
        load_sym(db->lib, "dbus_message_new_method_call", &db->new_method_call, sizeof(db->new_method_call)) &&
        load_sym(db->lib, "dbus_message_set_no_reply", &db->set_no_reply, sizeof(db->set_no_reply)) &&
        load_sym(db->lib, "dbus_message_unref", &db->message_unref, sizeof(db->message_unref));

    if (!ok) {
        dlclose(db->lib);
        db->lib = NULL;
        return false;
    }
    return true;
}

static void dbus_disconnect_state(MarkeeDbusState *db) {
    if (!db || !db->lib || !db->conn) return;
    db->close(db->conn);
    db->unref(db->conn);
    db->conn = NULL;
}

static bool dbus_ensure_connected(MarkeeDbusState *db) {
    const char *addr = getenv("DBUS_SESSION_BUS_ADDRESS");
    const char *xdg = getenv("XDG_RUNTIME_DIR");
    if ((!addr || !*addr) && (!xdg || !*xdg)) return false;
    if (!dbus_load_lib(db)) return false;

    if (db->conn && !db->get_is_connected(db->conn)) {
        dbus_disconnect_state(db);
    }
    if (db->conn) return true;

    struct mk_dbus_error err;
    db->error_init(&err);
    db->conn = db->bus_get_private(0 /* DBUS_BUS_SESSION */, &err);
    db->error_free(&err);
    if (!db->conn) return false;

    db->set_exit_on_disconnect(db->conn, 0);
    return true;
}

static void dbus_send_simulate_activity(MarkeeDbusState *db,
                                        const char *dest, const char *path,
                                        const char *iface) {
    struct mk_dbus_message *msg = db->new_method_call(dest, path, iface, "SimulateUserActivity");
    if (!msg) return;
    db->set_no_reply(msg, 1);
    (void)db->send(db->conn, msg, NULL);
    db->message_unref(msg);
}

static void dbus_pulse(MarkeeDbusState *db) {
    if (!dbus_ensure_connected(db)) return;
    dbus_send_simulate_activity(db, "org.freedesktop.ScreenSaver",
                                "/org/freedesktop/ScreenSaver",
                                "org.freedesktop.ScreenSaver");
    dbus_send_simulate_activity(db, "org.freedesktop.ScreenSaver",
                                "/ScreenSaver",
                                "org.freedesktop.ScreenSaver");
    dbus_send_simulate_activity(db, "org.gnome.ScreenSaver",
                                "/org/gnome/ScreenSaver",
                                "org.gnome.ScreenSaver");
    dbus_send_simulate_activity(db, "org.mate.ScreenSaver",
                                "/org/mate/ScreenSaver",
                                "org.mate.ScreenSaver");
    dbus_send_simulate_activity(db, "org.cinnamon.ScreenSaver",
                                "/org/cinnamon/ScreenSaver",
                                "org.cinnamon.ScreenSaver");
    db->flush(db->conn);
}

static void dbus_cleanup(MarkeeDbusState *db) {
    dbus_disconnect_state(db);
    if (db->lib) {
        dlclose(db->lib);
        db->lib = NULL;
    }
}

/* ---- Minimal libX11 ABI (loaded via dlopen("libX11.so.6")) ---- */

typedef void *(*fn_x_open_display)(const char *display_name);
typedef int (*fn_x_reset_screensaver)(void *display);
typedef int (*fn_x_flush)(void *display);
typedef int (*fn_x_close_display)(void *display);

typedef struct {
    void *lib;
    bool lib_tried;
    fn_x_open_display open_display;
    fn_x_reset_screensaver reset_screensaver;
    fn_x_flush flush;
    fn_x_close_display close_display;
    void *display;
} MarkeeX11State;

static bool x11_load_lib(MarkeeX11State *x) {
    if (x->lib) return true;
    if (x->lib_tried) return false;
    x->lib_tried = true;

    x->lib = dlopen("libX11.so.6", RTLD_LAZY | RTLD_LOCAL);
    if (!x->lib) return false;

    bool ok =
        load_sym(x->lib, "XOpenDisplay", &x->open_display, sizeof(x->open_display)) &&
        load_sym(x->lib, "XResetScreenSaver", &x->reset_screensaver, sizeof(x->reset_screensaver)) &&
        load_sym(x->lib, "XFlush", &x->flush, sizeof(x->flush)) &&
        load_sym(x->lib, "XCloseDisplay", &x->close_display, sizeof(x->close_display));

    if (!ok) {
        dlclose(x->lib);
        x->lib = NULL;
        return false;
    }
    return true;
}

static void x11_pulse(MarkeeX11State *x) {
    const char *env = getenv("DISPLAY");
    if (!env || !*env) return;
    if (!x11_load_lib(x)) return;
    if (!x->display) {
        x->display = x->open_display(NULL);
        if (!x->display) return;
    }
    (void)x->reset_screensaver(x->display);
    (void)x->flush(x->display);
}

static void x11_cleanup(MarkeeX11State *x) {
    if (x->lib && x->display) {
        (void)x->close_display(x->display);
        x->display = NULL;
    }
    if (x->lib) {
        dlclose(x->lib);
        x->lib = NULL;
    }
}

typedef struct {
    MarkeeWaylandState wl;
    MarkeeDbusState dbus;
    MarkeeX11State x11;
} MarkeeOsActivity;

static void os_activity_init(MarkeeOsActivity *os) {
    memset(os, 0, sizeof(*os));
}

static void os_activity_pulse(MarkeeOsActivity *os) {
    if (!os) return;
    wl_pulse(&os->wl);
    dbus_pulse(&os->dbus);
    x11_pulse(&os->x11);
}

static void os_activity_cleanup(MarkeeOsActivity *os) {
    if (!os) return;
    wl_cleanup(&os->wl);
    dbus_cleanup(&os->dbus);
    x11_cleanup(&os->x11);
}

#else

typedef struct {
    int unused;
} MarkeeOsActivity;

static void os_activity_init(MarkeeOsActivity *os) { (void)os; }
static void os_activity_pulse(MarkeeOsActivity *os) { (void)os; }
static void os_activity_cleanup(MarkeeOsActivity *os) { (void)os; }

#endif

/* --------------------------------------------------------------------------
 * Generic background worker & cooldown scheduler
 * -------------------------------------------------------------------------- */

struct MarkeeActivity {
    pthread_mutex_t lock;
    pthread_cond_t cond;
    pthread_t thread;
    bool thread_started;
    bool enabled;
    bool stopping;
    bool pending;
    bool has_last_pulse;
    double last_pulse_sec;
    double cooldown_sec;
    uint64_t pulses_completed;
    MarkeeActivityPulseFn custom_fn;
    void *custom_userdata;
};

static void *activity_worker(void *arg) {
    MarkeeActivity *act = (MarkeeActivity *)arg;
    MarkeeOsActivity os;
    bool use_os = (act->custom_fn == NULL);
    if (use_os) {
        os_activity_init(&os);
    }

    for (;;) {
        pthread_mutex_lock(&act->lock);
        while (!act->pending && !act->stopping) {
            pthread_cond_wait(&act->cond, &act->lock);
        }
        if (act->stopping) {
            pthread_mutex_unlock(&act->lock);
            break;
        }
        act->pending = false;
        MarkeeActivityPulseFn fn = act->custom_fn;
        void *ud = act->custom_userdata;
        pthread_mutex_unlock(&act->lock);

        if (fn) {
            fn(ud);
        } else {
            os_activity_pulse(&os);
        }

        pthread_mutex_lock(&act->lock);
        act->pulses_completed++;
        pthread_mutex_unlock(&act->lock);
    }

    if (use_os) {
        os_activity_cleanup(&os);
    }
    return NULL;
}

MarkeeActivity *activity_create_custom(bool enabled, double cooldown_sec,
                                       MarkeeActivityPulseFn fn, void *userdata) {
    MarkeeActivity *act = calloc(1, sizeof(*act));
    if (!act) return NULL;

    if (pthread_mutex_init(&act->lock, NULL) != 0) {
        free(act);
        return NULL;
    }
    if (pthread_cond_init(&act->cond, NULL) != 0) {
        pthread_mutex_destroy(&act->lock);
        free(act);
        return NULL;
    }

    act->enabled = enabled;
    act->cooldown_sec = (cooldown_sec >= 0.0) ? cooldown_sec : 0.0;
    act->custom_fn = fn;
    act->custom_userdata = userdata;

    if (enabled) {
        if (pthread_create(&act->thread, NULL, activity_worker, act) == 0) {
            act->thread_started = true;
        } else {
            act->enabled = false;
        }
    }
    return act;
}

MarkeeActivity *activity_create(bool enabled) {
    return activity_create_custom(enabled, MARKEE_ACTIVITY_DEFAULT_COOLDOWN_SEC, NULL, NULL);
}

void activity_destroy(MarkeeActivity *act) {
    if (!act) return;
    if (act->thread_started) {
        pthread_mutex_lock(&act->lock);
        act->stopping = true;
        pthread_cond_broadcast(&act->cond);
        pthread_mutex_unlock(&act->lock);
        pthread_join(act->thread, NULL);
        act->thread_started = false;
    }
    pthread_cond_destroy(&act->cond);
    pthread_mutex_destroy(&act->lock);
    free(act);
}

void activity_ping(MarkeeActivity *act, double now_sec) {
    if (!act) return;
    pthread_mutex_lock(&act->lock);
    if (act->enabled && !act->stopping) {
        if (!act->has_last_pulse ||
            now_sec < act->last_pulse_sec ||
            (now_sec - act->last_pulse_sec) >= act->cooldown_sec) {
            act->has_last_pulse = true;
            act->last_pulse_sec = now_sec;
            act->pending = true;
            pthread_cond_signal(&act->cond);
        }
    }
    pthread_mutex_unlock(&act->lock);
}

bool activity_is_enabled(const MarkeeActivity *act) {
    if (!act) return false;
    MarkeeActivity *m = (MarkeeActivity *)act;
    pthread_mutex_lock(&m->lock);
    bool en = m->enabled;
    pthread_mutex_unlock(&m->lock);
    return en;
}

uint64_t activity_pulse_count(const MarkeeActivity *act) {
    if (!act) return 0;
    MarkeeActivity *m = (MarkeeActivity *)act;
    pthread_mutex_lock(&m->lock);
    uint64_t n = m->pulses_completed;
    pthread_mutex_unlock(&m->lock);
    return n;
}
