#define _POSIX_C_SOURCE 200809L

#include "tray.h"

#if !defined(__linux__)

MarkeeTray *tray_start(const MarkeeTrayConfig *cfg) {
    (void)cfg;
    return NULL;
}
void tray_set_state(MarkeeTray *tray, const MarkeeAppState *state) {
    (void)tray;
    (void)state;
}
void tray_stop(MarkeeTray *tray) {
    (void)tray;
}

#else

#include <dlfcn.h>
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "programs.h"
#include "renderer.h"

/* ---- Minimal libdbus-1 ABI (loaded with dlopen("libdbus-1.so.3")) ---- */

typedef uint32_t dbool;
typedef struct MkDBusConnection MkDBusConnection;
typedef struct MkDBusMessage MkDBusMessage;

typedef struct {
    const char *name;
    const char *message;
    unsigned int dummy : 5;
    void *padding1;
} MkDBusError;

/* Opaque iterator storage; DBusMessageIter is 72 bytes on LP64, so 128 leaves room. */
typedef struct {
    void *pad[16];
} MkIter;

enum {
    T_BYTE = 'y', T_BOOL = 'b', T_INT32 = 'i', T_UINT32 = 'u', T_STRING = 's',
    T_OBJPATH = 'o', T_ARRAY = 'a', T_VARIANT = 'v', T_STRUCT = 'r', T_DICT = 'e'
};
enum { MSG_CALL = 1, MSG_RETURN = 2, MSG_ERROR = 3, MSG_SIGNAL = 4 };
enum { BUS_SESSION = 0, NAME_DO_NOT_QUEUE = 4 };

static struct {
    void *lib;
    dbool (*threads_init_default)(void);
    void (*error_init)(MkDBusError *);
    void (*error_free)(MkDBusError *);
    dbool (*error_is_set)(const MkDBusError *);
    MkDBusConnection *(*bus_get_private)(int, MkDBusError *);
    int (*bus_request_name)(MkDBusConnection *, const char *, unsigned, MkDBusError *);
    void (*bus_add_match)(MkDBusConnection *, const char *, MkDBusError *);
    void (*conn_set_exit_on_disconnect)(MkDBusConnection *, dbool);
    dbool (*conn_read_write)(MkDBusConnection *, int);
    MkDBusMessage *(*conn_pop_message)(MkDBusConnection *);
    dbool (*conn_send)(MkDBusConnection *, MkDBusMessage *, uint32_t *);
    void (*conn_flush)(MkDBusConnection *);
    void (*conn_close)(MkDBusConnection *);
    void (*conn_unref)(MkDBusConnection *);
    MkDBusMessage *(*msg_new_method_call)(const char *, const char *, const char *, const char *);
    MkDBusMessage *(*msg_new_method_return)(MkDBusMessage *);
    MkDBusMessage *(*msg_new_error)(MkDBusMessage *, const char *, const char *);
    MkDBusMessage *(*msg_new_signal)(const char *, const char *, const char *);
    int (*msg_get_type)(MkDBusMessage *);
    const char *(*msg_get_interface)(MkDBusMessage *);
    const char *(*msg_get_member)(MkDBusMessage *);
    const char *(*msg_get_path)(MkDBusMessage *);
    void (*msg_unref)(MkDBusMessage *);
    dbool (*iter_init)(MkDBusMessage *, MkIter *);
    void (*iter_init_append)(MkDBusMessage *, MkIter *);
    int (*iter_get_arg_type)(MkIter *);
    void (*iter_get_basic)(MkIter *, void *);
    dbool (*iter_next)(MkIter *);
    void (*iter_recurse)(MkIter *, MkIter *);
    dbool (*iter_append_basic)(MkIter *, int, const void *);
    dbool (*iter_append_fixed_array)(MkIter *, int, const void *, int);
    dbool (*iter_open_container)(MkIter *, int, const char *, MkIter *);
    dbool (*iter_close_container)(MkIter *, MkIter *);
} D;

/* ISO C11 -Wpedantic-safe dlsym loader (avoids a direct void* -> function pointer cast). */
static bool load_sym(const char *name, void *out_ptr, size_t sz) {
    void *sym = dlsym(D.lib, name);
    if (!sym) return false;
    memcpy(out_ptr, &sym, sz);
    return true;
}

#define SYM(field, name) ok = load_sym(name, &D.field, sizeof(D.field)) && ok

static bool dbus_load(void) {
    if (D.lib) return true;
    D.lib = dlopen("libdbus-1.so.3", RTLD_LAZY | RTLD_LOCAL);
    if (!D.lib) return false;
    bool ok = true;
    SYM(error_init, "dbus_error_init");
    SYM(error_free, "dbus_error_free");
    SYM(error_is_set, "dbus_error_is_set");
    SYM(bus_get_private, "dbus_bus_get_private");
    SYM(bus_request_name, "dbus_bus_request_name");
    SYM(bus_add_match, "dbus_bus_add_match");
    SYM(conn_set_exit_on_disconnect, "dbus_connection_set_exit_on_disconnect");
    SYM(conn_read_write, "dbus_connection_read_write");
    SYM(conn_pop_message, "dbus_connection_pop_message");
    SYM(conn_send, "dbus_connection_send");
    SYM(conn_flush, "dbus_connection_flush");
    SYM(conn_close, "dbus_connection_close");
    SYM(conn_unref, "dbus_connection_unref");
    SYM(msg_new_method_call, "dbus_message_new_method_call");
    SYM(msg_new_method_return, "dbus_message_new_method_return");
    SYM(msg_new_error, "dbus_message_new_error");
    SYM(msg_new_signal, "dbus_message_new_signal");
    SYM(msg_get_type, "dbus_message_get_type");
    SYM(msg_get_interface, "dbus_message_get_interface");
    SYM(msg_get_member, "dbus_message_get_member");
    SYM(msg_get_path, "dbus_message_get_path");
    SYM(msg_unref, "dbus_message_unref");
    SYM(iter_init, "dbus_message_iter_init");
    SYM(iter_init_append, "dbus_message_iter_init_append");
    SYM(iter_get_arg_type, "dbus_message_iter_get_arg_type");
    SYM(iter_get_basic, "dbus_message_iter_get_basic");
    SYM(iter_next, "dbus_message_iter_next");
    SYM(iter_recurse, "dbus_message_iter_recurse");
    SYM(iter_append_basic, "dbus_message_iter_append_basic");
    SYM(iter_append_fixed_array, "dbus_message_iter_append_fixed_array");
    SYM(iter_open_container, "dbus_message_iter_open_container");
    SYM(iter_close_container, "dbus_message_iter_close_container");
    (void)load_sym("dbus_threads_init_default", &D.threads_init_default, sizeof(D.threads_init_default));
    if (!ok) {
        dlclose(D.lib);
        memset(&D, 0, sizeof(D));
        return false;
    }
    if (D.threads_init_default) D.threads_init_default();
    return true;
}

/* ---- Menu model ---- */

#define SNI_PATH "/StatusNotifierItem"
#define MENU_PATH "/MenuBar"
#define SNI_IFACE "org.kde.StatusNotifierItem"
#define MENU_IFACE "com.canonical.dbusmenu"
#define PROPS_IFACE "org.freedesktop.DBus.Properties"
#define WATCHER_NAME "org.kde.StatusNotifierWatcher"

typedef enum { ACT_NONE, ACT_RAISE, ACT_CMD, ACT_WEB_UI, ACT_CONFIG, ACT_QUIT } TrayAct;
typedef enum { TOG_NONE, TOG_DEMO, TOG_MONO, TOG_ON_TOP, TOG_RECORD, TOG_SHAPE, TOG_CASE, TOG_PROGRAM } TrayToggle;

typedef struct {
    int id;
    int parent;
    char label[48];
    bool separator;
    bool submenu;
    bool needs_config;
    TrayToggle toggle;
    int toggle_arg;
    TrayAct act;
    int cmd;
    int arg;
} MenuItem;

#define MAX_ITEMS 64
#define ICON_PX 32

struct MarkeeTray {
    MarkeeAppQueue *appq;
    char host[64];
    uint16_t port;
    char token[256];
    char config_path[1024];
    int width, height;

    pthread_t thread;
    atomic_bool running;

    pthread_mutex_t lock;   /* guards state and revision */
    MarkeeAppState state;
    bool have_state;
    uint32_t revision;

    char bus_name[64];
    bool use_icon_name;
    uint8_t pixmap[ICON_PX * ICON_PX * 4];  /* ARGB32, network byte order */

    MenuItem items[MAX_ITEMS];
    int item_count;
};

static const char *const SHAPE_TITLES[MARKEE_PIXEL_COUNT] = {
    "Square LEDs", "Round LEDs", "SMD chips", "Marquee bulbs", "Monochrome LCD",
    "Vacuum fluorescent", "Incandescent", "Gas plasma", "Colour CRT", "Flip-dot"};
static const char *const CASE_TITLES[MARKEE_CASE_COUNT] = {
    "White", "Charcoal", "Orange", "Retro beige", "Auto (System)"};

static MenuItem *add_item(MarkeeTray *t, int id, int parent, const char *label) {
    if (t->item_count >= MAX_ITEMS) return NULL;
    MenuItem *it = &t->items[t->item_count++];
    memset(it, 0, sizeof(*it));
    it->id = id;
    it->parent = parent;
    snprintf(it->label, sizeof(it->label), "%s", label ? label : "");
    return it;
}

static void add_cmd(MarkeeTray *t, int id, int parent, const char *label, MarkeeCommand cmd, int arg,
                    TrayToggle toggle, int toggle_arg) {
    MenuItem *it = add_item(t, id, parent, label);
    if (!it) return;
    it->act = ACT_CMD;
    it->cmd = (int)cmd;
    it->arg = arg;
    it->toggle = toggle;
    it->toggle_arg = toggle_arg;
}

static void add_separator(MarkeeTray *t, int id) {
    MenuItem *it = add_item(t, id, 0, "");
    if (it) it->separator = true;
}

static void build_menu(MarkeeTray *t) {
    MenuItem *it;
    if ((it = add_item(t, 1, 0, "Show Window"))) it->act = ACT_RAISE;
    add_separator(t, 2);
    add_cmd(t, 3, 0, "Demo Animation", MARKEE_CMD_DEMO, 0, TOG_DEMO, 0);
    if ((it = add_item(t, 20, 0, "Run"))) it->submenu = true;
    for (int i = 0; i < MARKEE_PROG_COUNT; i++) {
        add_cmd(t, 300 + i, 20, programs_title(i), MARKEE_CMD_RUN, i, TOG_PROGRAM, i);
    }
    add_cmd(t, 4, 0, "Monochrome", MARKEE_CMD_MONO, 0, TOG_MONO, 0);
    add_cmd(t, 5, 0, "Keep Above Other Windows", MARKEE_CMD_ON_TOP, 0, TOG_ON_TOP, 0);
    if ((it = add_item(t, 6, 0, "Pixel Style"))) it->submenu = true;
    for (int i = 0; i < MARKEE_PIXEL_COUNT; i++) {
        add_cmd(t, 100 + i, 6, SHAPE_TITLES[i], MARKEE_CMD_SHAPE, i, TOG_SHAPE, i);
    }
    if ((it = add_item(t, 7, 0, "Case"))) it->submenu = true;
    for (int i = 0; i < MARKEE_CASE_COUNT; i++) {
        add_cmd(t, 200 + i, 7, CASE_TITLES[i], MARKEE_CMD_CASE, i, TOG_CASE, i);
    }
    add_cmd(t, 8, 0, "Brighter", MARKEE_CMD_BRIGHTER, 0, TOG_NONE, 0);
    add_cmd(t, 9, 0, "Dimmer", MARKEE_CMD_DIMMER, 0, TOG_NONE, 0);
    add_separator(t, 10);
    add_cmd(t, 11, 0, "Clear Display", MARKEE_CMD_CLEAR, 0, TOG_NONE, 0);
    add_cmd(t, 12, 0, "Record GIF", MARKEE_CMD_RECORD, 0, TOG_RECORD, 0);
    add_cmd(t, 13, 0, "Save Snapshot", MARKEE_CMD_SNAPSHOT, 0, TOG_NONE, 0);
    add_separator(t, 14);
    if ((it = add_item(t, 15, 0, "Open Web Playground"))) it->act = ACT_WEB_UI;
    if ((it = add_item(t, 16, 0, "Edit Config File"))) {
        it->act = ACT_CONFIG;
        it->needs_config = true;
    }
    add_cmd(t, 17, 0, "Save Display as Default", MARKEE_CMD_SAVE_DEFAULTS, 0, TOG_NONE, 0);
    t->items[t->item_count - 1].needs_config = true;
    add_separator(t, 18);
    if ((it = add_item(t, 19, 0, "Quit Markee"))) it->act = ACT_QUIT;
}

static const MenuItem *find_item(const MarkeeTray *t, int id) {
    for (int i = 0; i < t->item_count; i++) {
        if (t->items[i].id == id) return &t->items[i];
    }
    return NULL;
}

static int toggle_state(const MenuItem *it, const MarkeeAppState *st, bool have_state) {
    if (!have_state) return 0;
    switch (it->toggle) {
        case TOG_DEMO: return st->demo;
        case TOG_MONO: return st->mono;
        case TOG_ON_TOP: return st->on_top;
        case TOG_RECORD: return st->recording;
        case TOG_SHAPE: return (int)st->shape == it->toggle_arg;
        case TOG_CASE: return (int)st->case_theme == it->toggle_arg;
        case TOG_PROGRAM: return st->program == it->toggle_arg;
        case TOG_NONE: break;
    }
    return 0;
}

/* ---- Message building helpers ---- */

static void append_str(MkIter *it, const char *s) {
    const char *v = s ? s : "";
    D.iter_append_basic(it, T_STRING, &v);
}

static void append_i32(MkIter *it, int32_t v) {
    D.iter_append_basic(it, T_INT32, &v);
}

static void append_u32(MkIter *it, uint32_t v) {
    D.iter_append_basic(it, T_UINT32, &v);
}

static void append_bool(MkIter *it, bool b) {
    dbool v = b ? 1 : 0;
    D.iter_append_basic(it, T_BOOL, &v);
}

static void variant_basic(MkIter *it, int type, const void *val) {
    char sig[2] = {(char)type, '\0'};
    MkIter v;
    D.iter_open_container(it, T_VARIANT, sig, &v);
    D.iter_append_basic(&v, type, val);
    D.iter_close_container(it, &v);
}

static void dict_add(MkIter *dict, const char *key, int type, const void *val) {
    MkIter e;
    D.iter_open_container(dict, T_DICT, NULL, &e);
    append_str(&e, key);
    variant_basic(&e, type, val);
    D.iter_close_container(dict, &e);
}

static void dict_str(MkIter *dict, const char *key, const char *val) {
    dict_add(dict, key, T_STRING, &val);
}

static void dict_bool(MkIter *dict, const char *key, bool b) {
    dbool v = b ? 1 : 0;
    dict_add(dict, key, T_BOOL, &v);
}

static void dict_i32(MkIter *dict, const char *key, int32_t v) {
    dict_add(dict, key, T_INT32, &v);
}

/* ---- dbusmenu ---- */

static void append_item_props(MkIter *dict, const MarkeeTray *t, const MenuItem *it,
                              const MarkeeAppState *st, bool have_state) {
    if (it->separator) {
        dict_str(dict, "type", "separator");
        return;
    }
    dict_str(dict, "label", it->label);
    if (it->submenu) dict_str(dict, "children-display", "submenu");
    if (it->needs_config && !t->config_path[0]) dict_bool(dict, "enabled", false);
    if (it->toggle != TOG_NONE) {
        bool radio = it->toggle == TOG_SHAPE || it->toggle == TOG_CASE || it->toggle == TOG_PROGRAM;
        dict_str(dict, "toggle-type", radio ? "radio" : "checkmark");
        dict_i32(dict, "toggle-state", toggle_state(it, st, have_state));
    }
}

/* One layout node, (ia{sv}av), with its children down to depth (-1 = all). */
static void append_node(MkIter *out, const MarkeeTray *t, int id, int depth, const MarkeeAppState *st,
                        bool have_state) {
    MkIter s, props, kids;
    D.iter_open_container(out, T_STRUCT, NULL, &s);
    append_i32(&s, id);
    D.iter_open_container(&s, T_ARRAY, "{sv}", &props);
    const MenuItem *self = find_item(t, id);
    if (id == 0) dict_str(&props, "children-display", "submenu");
    else if (self) append_item_props(&props, t, self, st, have_state);
    D.iter_close_container(&s, &props);
    D.iter_open_container(&s, T_ARRAY, "v", &kids);
    if (depth != 0) {
        for (int i = 0; i < t->item_count; i++) {
            if (t->items[i].parent != id) continue;
            MkIter v;
            D.iter_open_container(&kids, T_VARIANT, "(ia{sv}av)", &v);
            append_node(&v, t, t->items[i].id, depth < 0 ? -1 : depth - 1, st, have_state);
            D.iter_close_container(&kids, &v);
        }
    }
    D.iter_close_container(&s, &kids);
    D.iter_close_container(out, &s);
}

static void snapshot_state(MarkeeTray *t, MarkeeAppState *st, bool *have_state, uint32_t *revision) {
    pthread_mutex_lock(&t->lock);
    *st = t->state;
    *have_state = t->have_state;
    if (revision) *revision = t->revision;
    pthread_mutex_unlock(&t->lock);
}

/* Open a URL or file with the desktop's handler, without waiting for it (double fork). */
static void open_external(const char *target) {
    pid_t pid = fork();
    if (pid == 0) {
        if (fork() == 0) {
            setsid();
            execlp("xdg-open", "xdg-open", target, (char *)NULL);
            _exit(127);
        }
        _exit(0);
    }
    if (pid > 0) waitpid(pid, NULL, 0);
}

static void mkdir_parents(const char *path) {
    char buf[1024];
    snprintf(buf, sizeof(buf), "%s", path);
    for (char *p = buf + 1; *p; p++) {
        if (*p != '/') continue;
        *p = '\0';
        mkdir(buf, 0700);
        *p = '/';
    }
}

static void run_item(MarkeeTray *t, const MenuItem *it) {
    AppqAction a = {.kind = APPQ_COMMAND};
    switch (it->act) {
        case ACT_NONE:
            return;
        case ACT_RAISE:
            a.kind = APPQ_RAISE;
            break;
        case ACT_QUIT:
            a.kind = APPQ_QUIT;
            break;
        case ACT_CMD:
            a.cmd = it->cmd;
            a.arg = it->arg;
            break;
        case ACT_WEB_UI: {
            const char *h = t->host;
            if (!*h || strcmp(h, "0.0.0.0") == 0) h = "127.0.0.1";
            else if (strcmp(h, "::") == 0) h = "::1";
            bool v6 = strchr(h, ':') != NULL;
            char url[512];
            if (t->token[0]) {
                snprintf(url, sizeof(url), "http://%s%s%s:%u/ui?token=%s", v6 ? "[" : "", h, v6 ? "]" : "",
                         (unsigned)t->port, t->token);
            } else {
                snprintf(url, sizeof(url), "http://%s%s%s:%u/ui", v6 ? "[" : "", h, v6 ? "]" : "",
                         (unsigned)t->port);
            }
            open_external(url);
            return;
        }
        case ACT_CONFIG: {
            if (!t->config_path[0]) return;
            struct stat sb;
            if (stat(t->config_path, &sb) != 0) {
                mkdir_parents(t->config_path);
                FILE *fp = fopen(t->config_path, "w");
                if (fp) {
                    fputs("# markee configuration. Every key is described in examples/config.ini\n"
                          "# and in man markee (CONFIGURATION).\n",
                          fp);
                    fclose(fp);
                }
            }
            open_external(t->config_path);
            return;
        }
    }
    appq_post(t->appq, &a);
}

static MkDBusMessage *menu_method(MarkeeTray *t, MkDBusMessage *m, const char *member) {
    MarkeeAppState st;
    bool have_state = false;
    uint32_t revision = 0;
    snapshot_state(t, &st, &have_state, &revision);
    MkIter args, out;
    bool has_args = D.iter_init(m, &args);

    if (strcmp(member, "GetLayout") == 0) {
        int32_t parent = 0, depth = -1;
        if (has_args && D.iter_get_arg_type(&args) == T_INT32) {
            D.iter_get_basic(&args, &parent);
            if (D.iter_next(&args) && D.iter_get_arg_type(&args) == T_INT32) D.iter_get_basic(&args, &depth);
        }
        if (parent != 0 && !find_item(t, parent)) {
            return D.msg_new_error(m, "org.freedesktop.DBus.Error.InvalidArgs", "no such menu item");
        }
        MkDBusMessage *r = D.msg_new_method_return(m);
        D.iter_init_append(r, &out);
        append_u32(&out, revision);
        append_node(&out, t, parent, depth, &st, have_state);
        return r;
    }
    if (strcmp(member, "GetGroupProperties") == 0) {
        int32_t ids[MAX_ITEMS + 1];
        int n = 0;
        if (has_args && D.iter_get_arg_type(&args) == T_ARRAY) {
            MkIter a;
            D.iter_recurse(&args, &a);
            while (D.iter_get_arg_type(&a) == T_INT32 && n < MAX_ITEMS) {
                D.iter_get_basic(&a, &ids[n++]);
                D.iter_next(&a);
            }
        }
        if (n == 0) {  /* an empty list means every item */
            for (int i = 0; i < t->item_count; i++) ids[n++] = t->items[i].id;
        }
        MkDBusMessage *r = D.msg_new_method_return(m);
        MkIter arr;
        D.iter_init_append(r, &out);
        D.iter_open_container(&out, T_ARRAY, "(ia{sv})", &arr);
        for (int i = 0; i < n; i++) {
            const MenuItem *it = find_item(t, ids[i]);
            if (!it) continue;
            MkIter s, props;
            D.iter_open_container(&arr, T_STRUCT, NULL, &s);
            append_i32(&s, it->id);
            D.iter_open_container(&s, T_ARRAY, "{sv}", &props);
            append_item_props(&props, t, it, &st, have_state);
            D.iter_close_container(&s, &props);
            D.iter_close_container(&arr, &s);
        }
        D.iter_close_container(&out, &arr);
        return r;
    }
    if (strcmp(member, "GetProperty") == 0) {
        int32_t id = 0;
        const char *name = "";
        if (has_args && D.iter_get_arg_type(&args) == T_INT32) {
            D.iter_get_basic(&args, &id);
            if (D.iter_next(&args) && D.iter_get_arg_type(&args) == T_STRING) D.iter_get_basic(&args, &name);
        }
        const MenuItem *it = find_item(t, id);
        if (!it) return D.msg_new_error(m, "org.freedesktop.DBus.Error.InvalidArgs", "no such menu item");
        MkDBusMessage *r = D.msg_new_method_return(m);
        D.iter_init_append(r, &out);
        if (strcmp(name, "toggle-state") == 0) {
            int32_t v = toggle_state(it, &st, have_state);
            variant_basic(&out, T_INT32, &v);
        } else if (strcmp(name, "enabled") == 0 || strcmp(name, "visible") == 0) {
            dbool v = !(strcmp(name, "enabled") == 0 && it->needs_config && !t->config_path[0]);
            variant_basic(&out, T_BOOL, &v);
        } else {
            const char *v = it->separator && strcmp(name, "type") == 0 ? "separator" : it->label;
            variant_basic(&out, T_STRING, &v);
        }
        return r;
    }
    if (strcmp(member, "Event") == 0 || strcmp(member, "EventGroup") == 0) {
        bool group = member[5] == 'G';
        MkIter list = args, ev;
        bool more = has_args;
        if (group && has_args && D.iter_get_arg_type(&args) == T_ARRAY) D.iter_recurse(&args, &list);
        while (more) {
            MkIter *src = &args;
            if (group) {
                if (D.iter_get_arg_type(&list) != T_STRUCT) break;
                D.iter_recurse(&list, &ev);
                src = &ev;
            }
            int32_t id = 0;
            const char *event_id = "";
            if (D.iter_get_arg_type(src) == T_INT32) {
                D.iter_get_basic(src, &id);
                if (D.iter_next(src) && D.iter_get_arg_type(src) == T_STRING) D.iter_get_basic(src, &event_id);
            }
            const MenuItem *it = find_item(t, id);
            if (it && strcmp(event_id, "clicked") == 0) run_item(t, it);
            more = group && D.iter_next(&list);
        }
        MkDBusMessage *r = D.msg_new_method_return(m);
        if (group) {
            MkIter arr;
            D.iter_init_append(r, &out);
            D.iter_open_container(&out, T_ARRAY, "i", &arr);  /* idErrors: none */
            D.iter_close_container(&out, &arr);
        }
        return r;
    }
    if (strcmp(member, "AboutToShow") == 0) {
        MkDBusMessage *r = D.msg_new_method_return(m);
        D.iter_init_append(r, &out);
        append_bool(&out, false);
        return r;
    }
    if (strcmp(member, "AboutToShowGroup") == 0) {
        MkDBusMessage *r = D.msg_new_method_return(m);
        MkIter a1, a2;
        D.iter_init_append(r, &out);
        D.iter_open_container(&out, T_ARRAY, "i", &a1);
        D.iter_close_container(&out, &a1);
        D.iter_open_container(&out, T_ARRAY, "i", &a2);
        D.iter_close_container(&out, &a2);
        return r;
    }
    return NULL;
}

/* ---- StatusNotifierItem ---- */

static void append_pixmaps(MkIter *it, const MarkeeTray *t, bool with_icon) {
    MkIter arr;
    D.iter_open_container(it, T_ARRAY, "(iiay)", &arr);
    if (with_icon) {
        MkIter s, bytes;
        D.iter_open_container(&arr, T_STRUCT, NULL, &s);
        append_i32(&s, ICON_PX);
        append_i32(&s, ICON_PX);
        D.iter_open_container(&s, T_ARRAY, "y", &bytes);
        const uint8_t *px = t->pixmap;
        D.iter_append_fixed_array(&bytes, T_BYTE, &px, (int)sizeof(t->pixmap));
        D.iter_close_container(&s, &bytes);
        D.iter_close_container(&arr, &s);
    }
    D.iter_close_container(it, &arr);
}

/* Append property name's value as a variant. False for an unknown property. */
static bool append_sni_prop(MkIter *it, const MarkeeTray *t, const char *name) {
    MkIter v;
    const char *s = NULL;
    if (strcmp(name, "Category") == 0) s = "ApplicationStatus";
    else if (strcmp(name, "Id") == 0) s = "markee";
    else if (strcmp(name, "Title") == 0) s = "Markee";
    else if (strcmp(name, "Status") == 0) s = "Active";
    else if (strcmp(name, "IconName") == 0) s = t->use_icon_name ? "markee" : "";
    else if (strcmp(name, "IconThemePath") == 0 || strcmp(name, "OverlayIconName") == 0 ||
             strcmp(name, "AttentionIconName") == 0 || strcmp(name, "AttentionMovieName") == 0) s = "";
    if (s) {
        variant_basic(it, T_STRING, &s);
        return true;
    }
    if (strcmp(name, "WindowId") == 0) {
        int32_t z = 0;
        variant_basic(it, T_INT32, &z);
        return true;
    }
    if (strcmp(name, "ItemIsMenu") == 0) {
        dbool f = 0;
        variant_basic(it, T_BOOL, &f);
        return true;
    }
    if (strcmp(name, "Menu") == 0) {
        const char *p = MENU_PATH;
        variant_basic(it, T_OBJPATH, &p);
        return true;
    }
    if (strcmp(name, "IconPixmap") == 0 || strcmp(name, "OverlayIconPixmap") == 0 ||
        strcmp(name, "AttentionIconPixmap") == 0) {
        D.iter_open_container(it, T_VARIANT, "a(iiay)", &v);
        append_pixmaps(&v, t, name[0] == 'I');
        D.iter_close_container(it, &v);
        return true;
    }
    if (strcmp(name, "ToolTip") == 0) {
        char desc[160];
        snprintf(desc, sizeof(desc), "%dx%d LED display on port %u", t->width, t->height, (unsigned)t->port);
        MkIter st;
        D.iter_open_container(it, T_VARIANT, "(sa(iiay)ss)", &v);
        D.iter_open_container(&v, T_STRUCT, NULL, &st);
        append_str(&st, "");
        append_pixmaps(&st, t, false);
        append_str(&st, "Markee");
        append_str(&st, desc);
        D.iter_close_container(&v, &st);
        D.iter_close_container(it, &v);
        return true;
    }
    return false;
}

static const char *const SNI_PROPS[] = {
    "Category", "Id", "Title", "Status", "WindowId", "IconName", "IconThemePath", "IconPixmap",
    "OverlayIconName", "OverlayIconPixmap", "AttentionIconName", "AttentionIconPixmap",
    "AttentionMovieName", "ToolTip", "ItemIsMenu", "Menu"};

static bool append_menu_prop(MkIter *it, const char *name) {
    if (strcmp(name, "Version") == 0) {
        uint32_t v = 3;
        variant_basic(it, T_UINT32, &v);
        return true;
    }
    const char *s = strcmp(name, "TextDirection") == 0 ? "ltr" : strcmp(name, "Status") == 0 ? "normal" : NULL;
    if (s) {
        variant_basic(it, T_STRING, &s);
        return true;
    }
    if (strcmp(name, "IconThemePath") == 0) {
        MkIter v, a;
        D.iter_open_container(it, T_VARIANT, "as", &v);
        D.iter_open_container(&v, T_ARRAY, "s", &a);
        D.iter_close_container(&v, &a);
        D.iter_close_container(it, &v);
        return true;
    }
    return false;
}

static const char *const MENU_PROPS[] = {"Version", "TextDirection", "Status", "IconThemePath"};

static MkDBusMessage *properties_method(MarkeeTray *t, MkDBusMessage *m, const char *member, const char *path) {
    MkIter args, out;
    const char *iface = "", *name = "";
    if (D.iter_init(m, &args) && D.iter_get_arg_type(&args) == T_STRING) {
        D.iter_get_basic(&args, &iface);
        if (D.iter_next(&args) && D.iter_get_arg_type(&args) == T_STRING) D.iter_get_basic(&args, &name);
    }
    bool sni = strcmp(path, SNI_PATH) == 0;
    bool menu = strcmp(path, MENU_PATH) == 0;
    if (strcmp(member, "Get") == 0) {
        MkDBusMessage *r = D.msg_new_method_return(m);
        D.iter_init_append(r, &out);
        bool ok = sni ? append_sni_prop(&out, t, name) : menu ? append_menu_prop(&out, name) : false;
        if (ok) return r;
        D.msg_unref(r);
        return D.msg_new_error(m, "org.freedesktop.DBus.Error.UnknownProperty", "unknown property");
    }
    if (strcmp(member, "GetAll") == 0) {
        MkDBusMessage *r = D.msg_new_method_return(m);
        MkIter dict;
        D.iter_init_append(r, &out);
        D.iter_open_container(&out, T_ARRAY, "{sv}", &dict);
        bool want_sni = sni && (!*iface || strcmp(iface, SNI_IFACE) == 0);
        bool want_menu = menu && (!*iface || strcmp(iface, MENU_IFACE) == 0);
        size_t n = want_sni ? sizeof(SNI_PROPS) / sizeof(SNI_PROPS[0])
                            : want_menu ? sizeof(MENU_PROPS) / sizeof(MENU_PROPS[0]) : 0;
        for (size_t i = 0; i < n; i++) {
            MkIter e;
            const char *key = want_sni ? SNI_PROPS[i] : MENU_PROPS[i];
            D.iter_open_container(&dict, T_DICT, NULL, &e);
            append_str(&e, key);
            if (want_sni) append_sni_prop(&e, t, key);
            else append_menu_prop(&e, key);
            D.iter_close_container(&dict, &e);
        }
        D.iter_close_container(&out, &dict);
        return r;
    }
    return D.msg_new_error(m, "org.freedesktop.DBus.Error.PropertyReadOnly", "properties are read-only");
}

static const char INTROSPECT_SNI[] =
    "<!DOCTYPE node PUBLIC \"-//freedesktop//DTD D-BUS Object Introspection 1.0//EN\" "
    "\"http://www.freedesktop.org/standards/dbus/1.0/introspect.dtd\">\n"
    "<node>\n"
    " <interface name=\"org.kde.StatusNotifierItem\">\n"
    "  <property name=\"Category\" type=\"s\" access=\"read\"/>\n"
    "  <property name=\"Id\" type=\"s\" access=\"read\"/>\n"
    "  <property name=\"Title\" type=\"s\" access=\"read\"/>\n"
    "  <property name=\"Status\" type=\"s\" access=\"read\"/>\n"
    "  <property name=\"WindowId\" type=\"i\" access=\"read\"/>\n"
    "  <property name=\"IconName\" type=\"s\" access=\"read\"/>\n"
    "  <property name=\"IconThemePath\" type=\"s\" access=\"read\"/>\n"
    "  <property name=\"IconPixmap\" type=\"a(iiay)\" access=\"read\"/>\n"
    "  <property name=\"OverlayIconName\" type=\"s\" access=\"read\"/>\n"
    "  <property name=\"OverlayIconPixmap\" type=\"a(iiay)\" access=\"read\"/>\n"
    "  <property name=\"AttentionIconName\" type=\"s\" access=\"read\"/>\n"
    "  <property name=\"AttentionIconPixmap\" type=\"a(iiay)\" access=\"read\"/>\n"
    "  <property name=\"AttentionMovieName\" type=\"s\" access=\"read\"/>\n"
    "  <property name=\"ToolTip\" type=\"(sa(iiay)ss)\" access=\"read\"/>\n"
    "  <property name=\"ItemIsMenu\" type=\"b\" access=\"read\"/>\n"
    "  <property name=\"Menu\" type=\"o\" access=\"read\"/>\n"
    "  <method name=\"ContextMenu\"><arg name=\"x\" type=\"i\" direction=\"in\"/><arg name=\"y\" type=\"i\" direction=\"in\"/></method>\n"
    "  <method name=\"Activate\"><arg name=\"x\" type=\"i\" direction=\"in\"/><arg name=\"y\" type=\"i\" direction=\"in\"/></method>\n"
    "  <method name=\"SecondaryActivate\"><arg name=\"x\" type=\"i\" direction=\"in\"/><arg name=\"y\" type=\"i\" direction=\"in\"/></method>\n"
    "  <method name=\"Scroll\"><arg name=\"delta\" type=\"i\" direction=\"in\"/><arg name=\"orientation\" type=\"s\" direction=\"in\"/></method>\n"
    "  <signal name=\"NewTitle\"/><signal name=\"NewIcon\"/><signal name=\"NewToolTip\"/>\n"
    "  <signal name=\"NewStatus\"><arg name=\"status\" type=\"s\"/></signal>\n"
    " </interface>\n"
    " <interface name=\"org.freedesktop.DBus.Properties\">\n"
    "  <method name=\"Get\"><arg type=\"s\" direction=\"in\"/><arg type=\"s\" direction=\"in\"/><arg type=\"v\" direction=\"out\"/></method>\n"
    "  <method name=\"GetAll\"><arg type=\"s\" direction=\"in\"/><arg type=\"a{sv}\" direction=\"out\"/></method>\n"
    " </interface>\n"
    " <interface name=\"org.freedesktop.DBus.Introspectable\">\n"
    "  <method name=\"Introspect\"><arg type=\"s\" direction=\"out\"/></method>\n"
    " </interface>\n"
    "</node>\n";

static const char INTROSPECT_MENU[] =
    "<!DOCTYPE node PUBLIC \"-//freedesktop//DTD D-BUS Object Introspection 1.0//EN\" "
    "\"http://www.freedesktop.org/standards/dbus/1.0/introspect.dtd\">\n"
    "<node>\n"
    " <interface name=\"com.canonical.dbusmenu\">\n"
    "  <property name=\"Version\" type=\"u\" access=\"read\"/>\n"
    "  <property name=\"TextDirection\" type=\"s\" access=\"read\"/>\n"
    "  <property name=\"Status\" type=\"s\" access=\"read\"/>\n"
    "  <property name=\"IconThemePath\" type=\"as\" access=\"read\"/>\n"
    "  <method name=\"GetLayout\"><arg type=\"i\" name=\"parentId\" direction=\"in\"/><arg type=\"i\" name=\"recursionDepth\" direction=\"in\"/><arg type=\"as\" name=\"propertyNames\" direction=\"in\"/><arg type=\"u\" name=\"revision\" direction=\"out\"/><arg type=\"(ia{sv}av)\" name=\"layout\" direction=\"out\"/></method>\n"
    "  <method name=\"GetGroupProperties\"><arg type=\"ai\" name=\"ids\" direction=\"in\"/><arg type=\"as\" name=\"propertyNames\" direction=\"in\"/><arg type=\"a(ia{sv})\" name=\"properties\" direction=\"out\"/></method>\n"
    "  <method name=\"GetProperty\"><arg type=\"i\" name=\"id\" direction=\"in\"/><arg type=\"s\" name=\"name\" direction=\"in\"/><arg type=\"v\" name=\"value\" direction=\"out\"/></method>\n"
    "  <method name=\"Event\"><arg type=\"i\" name=\"id\" direction=\"in\"/><arg type=\"s\" name=\"eventId\" direction=\"in\"/><arg type=\"v\" name=\"data\" direction=\"in\"/><arg type=\"u\" name=\"timestamp\" direction=\"in\"/></method>\n"
    "  <method name=\"EventGroup\"><arg type=\"a(isvu)\" name=\"events\" direction=\"in\"/><arg type=\"ai\" name=\"idErrors\" direction=\"out\"/></method>\n"
    "  <method name=\"AboutToShow\"><arg type=\"i\" name=\"id\" direction=\"in\"/><arg type=\"b\" name=\"needUpdate\" direction=\"out\"/></method>\n"
    "  <method name=\"AboutToShowGroup\"><arg type=\"ai\" name=\"ids\" direction=\"in\"/><arg type=\"ai\" name=\"updatesNeeded\" direction=\"out\"/><arg type=\"ai\" name=\"idErrors\" direction=\"out\"/></method>\n"
    "  <signal name=\"ItemsPropertiesUpdated\"><arg type=\"a(ia{sv})\" name=\"updatedProps\"/><arg type=\"a(ias)\" name=\"removedProps\"/></signal>\n"
    "  <signal name=\"LayoutUpdated\"><arg type=\"u\" name=\"revision\"/><arg type=\"i\" name=\"parent\"/></signal>\n"
    " </interface>\n"
    " <interface name=\"org.freedesktop.DBus.Properties\">\n"
    "  <method name=\"Get\"><arg type=\"s\" direction=\"in\"/><arg type=\"s\" direction=\"in\"/><arg type=\"v\" direction=\"out\"/></method>\n"
    "  <method name=\"GetAll\"><arg type=\"s\" direction=\"in\"/><arg type=\"a{sv}\" direction=\"out\"/></method>\n"
    " </interface>\n"
    " <interface name=\"org.freedesktop.DBus.Introspectable\">\n"
    "  <method name=\"Introspect\"><arg type=\"s\" direction=\"out\"/></method>\n"
    " </interface>\n"
    "</node>\n";

static const char INTROSPECT_ROOT[] =
    "<!DOCTYPE node PUBLIC \"-//freedesktop//DTD D-BUS Object Introspection 1.0//EN\" "
    "\"http://www.freedesktop.org/standards/dbus/1.0/introspect.dtd\">\n"
    "<node>\n <node name=\"StatusNotifierItem\"/>\n <node name=\"MenuBar\"/>\n</node>\n";

static bool streq(const char *a, const char *b) {
    return a && b && strcmp(a, b) == 0;
}

static void sni_register(MarkeeTray *t, MkDBusConnection *c) {
    MkDBusMessage *m = D.msg_new_method_call(WATCHER_NAME, "/StatusNotifierWatcher", WATCHER_NAME,
                                             "RegisterStatusNotifierItem");
    if (!m) return;
    MkIter it;
    D.iter_init_append(m, &it);
    append_str(&it, t->bus_name);
    D.conn_send(c, m, NULL);
    D.msg_unref(m);
    D.conn_flush(c);
}

static void handle_message(MarkeeTray *t, MkDBusConnection *c, MkDBusMessage *m) {
    int type = D.msg_get_type(m);
    const char *iface = D.msg_get_interface(m);
    const char *member = D.msg_get_member(m);
    const char *path = D.msg_get_path(m);

    if (type == MSG_SIGNAL) {
        /* The tray host (re)started: register again. */
        if (streq(iface, "org.freedesktop.DBus") && streq(member, "NameOwnerChanged")) {
            MkIter a;
            const char *name = "", *old_owner = "", *new_owner = "";
            if (D.iter_init(m, &a) && D.iter_get_arg_type(&a) == T_STRING) {
                D.iter_get_basic(&a, &name);
                if (D.iter_next(&a) && D.iter_get_arg_type(&a) == T_STRING) D.iter_get_basic(&a, &old_owner);
                if (D.iter_next(&a) && D.iter_get_arg_type(&a) == T_STRING) D.iter_get_basic(&a, &new_owner);
            }
            if (streq(name, WATCHER_NAME) && new_owner[0]) sni_register(t, c);
        }
        return;
    }
    if (type != MSG_CALL || !member || !path) return;

    MkDBusMessage *reply = NULL;
    bool sni = streq(path, SNI_PATH);
    bool menu = streq(path, MENU_PATH);
    if (streq(iface, "org.freedesktop.DBus.Introspectable") && streq(member, "Introspect")) {
        const char *xml = sni ? INTROSPECT_SNI : menu ? INTROSPECT_MENU : INTROSPECT_ROOT;
        reply = D.msg_new_method_return(m);
        MkIter out;
        D.iter_init_append(reply, &out);
        append_str(&out, xml);
    } else if (streq(iface, "org.freedesktop.DBus.Peer") && streq(member, "Ping")) {
        reply = D.msg_new_method_return(m);
    } else if (streq(iface, PROPS_IFACE) && (sni || menu)) {
        reply = properties_method(t, m, member, path);
    } else if (sni && (!iface || streq(iface, SNI_IFACE))) {
        AppqAction a = {.kind = APPQ_COMMAND};
        bool post = true;
        if (strcmp(member, "Activate") == 0) {
            a.kind = APPQ_RAISE;
        } else if (strcmp(member, "SecondaryActivate") == 0) {
            a.cmd = MARKEE_CMD_DEMO;
        } else if (strcmp(member, "Scroll") == 0) {
            MkIter args;
            int32_t delta = 0;
            const char *orient = "vertical";
            if (D.iter_init(m, &args) && D.iter_get_arg_type(&args) == T_INT32) {
                D.iter_get_basic(&args, &delta);
                if (D.iter_next(&args) && D.iter_get_arg_type(&args) == T_STRING) D.iter_get_basic(&args, &orient);
            }
            post = delta != 0 && strcasecmp(orient, "horizontal") != 0;
            a.cmd = delta > 0 ? MARKEE_CMD_BRIGHTER : MARKEE_CMD_DIMMER;
        } else {
            post = false;  /* ContextMenu: the host shows our dbusmenu itself */
        }
        if (post) appq_post(t->appq, &a);
        reply = D.msg_new_method_return(m);
    } else if (menu && (!iface || streq(iface, MENU_IFACE))) {
        reply = menu_method(t, m, member);
    }
    if (!reply) reply = D.msg_new_error(m, "org.freedesktop.DBus.Error.UnknownMethod", "unknown method");
    if (reply) {
        D.conn_send(c, reply, NULL);
        D.msg_unref(reply);
    }
}

static void emit_layout_updated(MkDBusConnection *c, uint32_t revision) {
    MkDBusMessage *s = D.msg_new_signal(MENU_PATH, MENU_IFACE, "LayoutUpdated");
    if (!s) return;
    MkIter it;
    D.iter_init_append(s, &it);
    append_u32(&it, revision);
    append_i32(&it, 0);
    D.conn_send(c, s, NULL);
    D.msg_unref(s);
}

static void *tray_thread_main(void *arg) {
    MarkeeTray *t = arg;
    MkDBusError err;
    D.error_init(&err);
    MkDBusConnection *c = D.bus_get_private(BUS_SESSION, &err);
    if (!c) {
        D.error_free(&err);
        return NULL;
    }
    D.conn_set_exit_on_disconnect(c, 0);

    snprintf(t->bus_name, sizeof(t->bus_name), "org.kde.StatusNotifierItem-%d-1", (int)getpid());
    D.bus_request_name(c, t->bus_name, NAME_DO_NOT_QUEUE, &err);
    if (D.error_is_set(&err)) D.error_free(&err);
    D.bus_add_match(c,
                    "type='signal',sender='org.freedesktop.DBus',interface='org.freedesktop.DBus',"
                    "member='NameOwnerChanged',arg0='" WATCHER_NAME "'",
                    &err);
    if (D.error_is_set(&err)) D.error_free(&err);
    sni_register(t, c);

    uint32_t sent_revision = 0;
    pthread_mutex_lock(&t->lock);
    sent_revision = t->revision;
    pthread_mutex_unlock(&t->lock);

    while (atomic_load(&t->running)) {
        if (!D.conn_read_write(c, 100)) break;  /* the bus went away */
        MkDBusMessage *m;
        while ((m = D.conn_pop_message(c)) != NULL) {
            handle_message(t, c, m);
            D.msg_unref(m);
        }
        pthread_mutex_lock(&t->lock);
        uint32_t rev = t->revision;
        pthread_mutex_unlock(&t->lock);
        if (rev != sent_revision) {
            emit_layout_updated(c, rev);
            sent_revision = rev;
        }
    }
    D.conn_flush(c);
    D.conn_close(c);
    D.conn_unref(c);
    return NULL;
}

/* ---- Icon ---- */

static void hsv_to_rgb(double h, double s, double v, uint8_t *r, uint8_t *g, uint8_t *b) {
    double hh = fmod(h, 1.0) * 6.0;
    int i = (int)hh;
    double f = hh - i, p = v * (1 - s), q = v * (1 - f * s), u = v * (1 - (1 - f) * s);
    double rr, gg, bb;
    switch (i) {
        case 0: rr = v; gg = u; bb = p; break;
        case 1: rr = q; gg = v; bb = p; break;
        case 2: rr = p; gg = v; bb = u; break;
        case 3: rr = p; gg = q; bb = v; break;
        case 4: rr = u; gg = p; bb = v; break;
        default: rr = v; gg = p; bb = q; break;
    }
    *r = (uint8_t)lround(rr * 255);
    *g = (uint8_t)lround(gg * 255);
    *b = (uint8_t)lround(bb * 255);
}

static void put_px(uint8_t *px, int x, int y, uint8_t a, uint8_t r, uint8_t g, uint8_t b) {
    if (x < 0 || y < 0 || x >= ICON_PX || y >= ICON_PX) return;
    uint8_t *p = px + (y * ICON_PX + x) * 4;
    p[0] = a;
    p[1] = r;
    p[2] = g;
    p[3] = b;
}

static bool in_rounded(int x, int y, int x0, int y0, int x1, int y1, int rad) {
    if (x < x0 || x > x1 || y < y0 || y > y1) return false;
    int cx = x < x0 + rad ? x0 + rad : (x > x1 - rad ? x1 - rad : x);
    int cy = y < y0 + rad ? y0 + rad : (y > y1 - rad ? y1 - rad : y);
    int dx = x - cx, dy = y - cy;
    return dx * dx + dy * dy <= rad * rad;
}

/* The app icon in miniature: a dark case, a black panel and an "M" of colored LEDs. */
static void make_pixmap(uint8_t *px) {
    static const char *const GLYPH[7] = {
        "#.......#", "##.....##", "#.#...#.#", "#..#.#..#", "#...#...#", "#.......#", "#.......#"};
    memset(px, 0, ICON_PX * ICON_PX * 4);
    for (int y = 0; y < ICON_PX; y++) {
        for (int x = 0; x < ICON_PX; x++) {
            if (in_rounded(x, y, 2, 2, 29, 29, 7)) put_px(px, x, y, 255, 0x29, 0x2a, 0x2e);
            if (in_rounded(x, y, 4, 4, 27, 27, 3)) put_px(px, x, y, 255, 0, 0, 0);
        }
    }
    for (int r = 0; r < 7; r++) {
        for (int c = 0; c < 9; c++) {
            uint8_t cr = 0x30, cg = 0x30, cb = 0x30;
            if (GLYPH[r][c] == '#') hsv_to_rgb(0.02 + 0.55 * (c + 1) / 10.0, 0.85, 1.0, &cr, &cg, &cb);
            int x0 = 6 + c * 2 + (c > 4 ? 1 : 0), y0 = 8 + r * 2 + (r > 3 ? 1 : 0);
            put_px(px, x0, y0, 255, cr, cg, cb);
            if (GLYPH[r][c] == '#') {
                put_px(px, x0 + 1, y0, 255, cr, cg, cb);
                put_px(px, x0, y0 + 1, 255, cr, cg, cb);
                put_px(px, x0 + 1, y0 + 1, 255, cr, cg, cb);
            }
        }
    }
}

/* Whether the installed theme icon (make install / packages) is there for IconName. */
static bool icon_installed(void) {
    char dirs[2048];
    const char *home = getenv("HOME");
    const char *data_home = getenv("XDG_DATA_HOME");
    const char *data_dirs = getenv("XDG_DATA_DIRS");
    char home_share[1024] = {0};
    if (data_home && *data_home) snprintf(home_share, sizeof(home_share), "%s", data_home);
    else if (home && *home) snprintf(home_share, sizeof(home_share), "%s/.local/share", home);
    snprintf(dirs, sizeof(dirs), "%s:%s", home_share,
             data_dirs && *data_dirs ? data_dirs : "/usr/local/share:/usr/share");
    char *save = NULL;
    for (char *d = strtok_r(dirs, ":", &save); d; d = strtok_r(NULL, ":", &save)) {
        if (!*d) continue;
        char path[1200];
        struct stat sb;
        snprintf(path, sizeof(path), "%s/icons/hicolor/scalable/apps/markee.svg", d);
        if (stat(path, &sb) == 0) return true;
        snprintf(path, sizeof(path), "%s/icons/hicolor/48x48/apps/markee.png", d);
        if (stat(path, &sb) == 0) return true;
    }
    return false;
}

/* ---- Public API ---- */

MarkeeTray *tray_start(const MarkeeTrayConfig *cfg) {
    if (!cfg || !cfg->appq) return NULL;
    if (!getenv("DBUS_SESSION_BUS_ADDRESS") && !getenv("XDG_RUNTIME_DIR")) return NULL;
    if (!dbus_load()) return NULL;

    MarkeeTray *t = calloc(1, sizeof(*t));
    if (!t) return NULL;
    t->appq = cfg->appq;
    snprintf(t->host, sizeof(t->host), "%s", cfg->host ? cfg->host : "127.0.0.1");
    t->port = cfg->port;
    snprintf(t->token, sizeof(t->token), "%s", cfg->token ? cfg->token : "");
    snprintf(t->config_path, sizeof(t->config_path), "%s", cfg->config_path ? cfg->config_path : "");
    t->width = cfg->width;
    t->height = cfg->height;
    t->revision = 1;
    t->use_icon_name = icon_installed();
    make_pixmap(t->pixmap);
    build_menu(t);
    if (pthread_mutex_init(&t->lock, NULL) != 0) {
        free(t);
        return NULL;
    }
    atomic_store(&t->running, true);
    if (pthread_create(&t->thread, NULL, tray_thread_main, t) != 0) {
        pthread_mutex_destroy(&t->lock);
        free(t);
        return NULL;
    }
    return t;
}

void tray_set_state(MarkeeTray *t, const MarkeeAppState *state) {
    if (!t || !state) return;
    pthread_mutex_lock(&t->lock);
    if (!t->have_state || memcmp(&t->state, state, sizeof(*state)) != 0) {
        t->state = *state;
        t->have_state = true;
        t->revision++;
    }
    pthread_mutex_unlock(&t->lock);
}

void tray_stop(MarkeeTray *t) {
    if (!t) return;
    atomic_store(&t->running, false);
    pthread_join(t->thread, NULL);
    pthread_mutex_destroy(&t->lock);
    free(t);
}

#endif /* __linux__ */
