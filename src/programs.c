#define _POSIX_C_SOURCE 200809L
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#endif

#include "programs.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <math.h>
#include <net/if.h>
#include <netdb.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach/mach.h>
#include <sys/sysctl.h>
#endif

#include "lauxlib.h"
#include "lua.h"
#include "lualib.h"

#include "draw.h"
#include "log.h"
#include "json.h"
#include "lua_programs_gen.h"

extern char **environ;

#define LUA_MEM_LIMIT       (16u * 1024u * 1024u)
#define LUA_MAX_SCRIPT_SIZE (256u * 1024u)
#define LUA_MAX_JSON_OUT    (256u * 1024u)
#define LUA_MAX_JSON_DEPTH  16
#define LUA_HTTP_MAX_REPLY  (512u * 1024u)
#define LUA_HTTP_MAX_PARAMS 24

static const char *const PROGRAM_NAMES[MARKEE_PROG_COUNT] = {
    "demo", "clock", "weather", "life", "shapes", "plasma", "jump", "pomodoro",
    "sky", "sysmon", "carousel", "now_playing", "uptime", "next_meeting",
    "git_watch", "pr_watch", "log_watch",
};

static const char *const PROGRAM_TITLES[MARKEE_PROG_COUNT] = {
    "Demo Animation", "LED Clock", "Weather", "Game of Life",
    "Random Shapes", "Plasma", "Jump Game", "Pomodoro Timer",
    "Sun & Moon", "System Monitor", "Carousel", "Now Playing",
    "Uptime Monitor", "Next Meeting", "Git Watcher", "PR Watcher",
    "Log Watcher",
};

typedef struct {
    const unsigned char *code;
    size_t len;
} BuiltinLuaSource;

static const BuiltinLuaSource BUILTIN_LUA[MARKEE_PROG_COUNT] = {
    [MARKEE_PROG_DEMO]         = {NULL, 0},
    [MARKEE_PROG_CLOCK]        = {LUA_PROG_CLOCK, sizeof(LUA_PROG_CLOCK) - 1},
    [MARKEE_PROG_WEATHER]      = {LUA_PROG_WEATHER, sizeof(LUA_PROG_WEATHER) - 1},
    [MARKEE_PROG_LIFE]         = {LUA_PROG_LIFE, sizeof(LUA_PROG_LIFE) - 1},
    [MARKEE_PROG_SHAPES]       = {LUA_PROG_SHAPES, sizeof(LUA_PROG_SHAPES) - 1},
    [MARKEE_PROG_PLASMA]       = {LUA_PROG_PLASMA, sizeof(LUA_PROG_PLASMA) - 1},
    [MARKEE_PROG_JUMP]         = {LUA_PROG_JUMP, sizeof(LUA_PROG_JUMP) - 1},
    [MARKEE_PROG_POMODORO]     = {LUA_PROG_POMODORO, sizeof(LUA_PROG_POMODORO) - 1},
    [MARKEE_PROG_SKY]          = {LUA_PROG_SKY, sizeof(LUA_PROG_SKY) - 1},
    [MARKEE_PROG_SYSMON]       = {LUA_PROG_SYSMON, sizeof(LUA_PROG_SYSMON) - 1},
    [MARKEE_PROG_CAROUSEL]     = {LUA_PROG_CAROUSEL, sizeof(LUA_PROG_CAROUSEL) - 1},
    [MARKEE_PROG_NOW_PLAYING]  = {LUA_PROG_NOW_PLAYING, sizeof(LUA_PROG_NOW_PLAYING) - 1},
    [MARKEE_PROG_UPTIME]       = {LUA_PROG_UPTIME, sizeof(LUA_PROG_UPTIME) - 1},
    [MARKEE_PROG_NEXT_MEETING] = {LUA_PROG_NEXT_MEETING, sizeof(LUA_PROG_NEXT_MEETING) - 1},
    [MARKEE_PROG_GIT_WATCH]    = {LUA_PROG_GIT_WATCH, sizeof(LUA_PROG_GIT_WATCH) - 1},
    [MARKEE_PROG_PR_WATCH]     = {LUA_PROG_PR_WATCH, sizeof(LUA_PROG_PR_WATCH) - 1},
    [MARKEE_PROG_LOG_WATCH]    = {LUA_PROG_LOG_WATCH, sizeof(LUA_PROG_LOG_WATCH) - 1},
};

/* Lock order:
 *   1. g_run_lock serializes programs_run*()/programs_shutdown() and joining the Lua worker.
 *   2. g_lock guards shared runtime state below. Never call disp/audio/lua functions while
 *      holding g_lock. */
static pthread_mutex_t g_run_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cond = PTHREAD_COND_INITIALIZER;

static MarkeeProgramOptions g_defaults;
static MarkeeAudio *g_audio;

static uint8_t *g_frame;
static size_t g_frame_bytes;
static bool g_has_frame;

static pthread_t g_worker_thread;
static bool g_worker_started;
static bool g_worker_done;
static bool g_first_frame;
static _Atomic bool g_stop_flag;
static pid_t g_child_pid;
static unsigned g_gen;

static char g_running_name[64];
static char g_running_path[512];

/* ---- Public metadata & option accessors ---- */

const char *programs_name(int program) {
    return (program >= 0 && program < MARKEE_PROG_COUNT) ? PROGRAM_NAMES[program] : NULL;
}

const char *programs_title(int program) {
    return (program >= 0 && program < MARKEE_PROG_COUNT) ? PROGRAM_TITLES[program] : NULL;
}

int programs_parse(const char *name) {
    if (!name) return -1;
    for (int i = 0; i < MARKEE_PROG_COUNT; i++) {
        if (strcasecmp(name, PROGRAM_NAMES[i]) == 0) return i;
    }
    return -1;
}

void programs_set_audio(MarkeeAudio *audio) {
    pthread_mutex_lock(&g_lock);
    g_audio = audio;
    pthread_mutex_unlock(&g_lock);
}

void programs_set_defaults(const MarkeeProgramOptions *opts) {
    if (!opts) return;
    pthread_mutex_lock(&g_lock);
    g_defaults = *opts;
    pthread_mutex_unlock(&g_lock);
}

void programs_get_defaults(MarkeeProgramOptions *out) {
    if (!out) return;
    pthread_mutex_lock(&g_lock);
    *out = g_defaults;
    pthread_mutex_unlock(&g_lock);
}

bool programs_get_running_name(MarkeeDisplay *disp, char *out, size_t out_size) {
    if (!disp || !out || out_size == 0) return false;
    int prog = display_get_program(disp);
    if (prog < 0) return false;
    if (prog < MARKEE_PROG_COUNT) {
        snprintf(out, out_size, "%s", PROGRAM_NAMES[prog]);
        return true;
    }
    if (prog == MARKEE_PROG_SCRIPT) {
        pthread_mutex_lock(&g_lock);
        bool ok = g_running_name[0] != '\0';
        if (ok) snprintf(out, out_size, "%s", g_running_name);
        pthread_mutex_unlock(&g_lock);
        return ok;
    }
    return false;
}

bool programs_get_running_path(MarkeeDisplay *disp, char *out, size_t out_size) {
    if (!disp || !out || out_size == 0) return false;
    if (display_get_program(disp) != MARKEE_PROG_SCRIPT) return false;
    pthread_mutex_lock(&g_lock);
    bool ok = g_running_path[0] != '\0';
    if (ok) snprintf(out, out_size, "%s", g_running_path);
    pthread_mutex_unlock(&g_lock);
    return ok;
}

/* ---- User Lua script discovery (~/.config/markee/scripts/ .lua files) ---- */

bool programs_user_scripts_dir(char *out, size_t out_size) {
    if (!out || out_size == 0) return false;
    const char *xdg = getenv("XDG_CONFIG_HOME");
    if (xdg && *xdg) {
        int n = snprintf(out, out_size, "%s/markee/scripts", xdg);
        return n > 0 && (size_t)n < out_size;
    }
    const char *home = getenv("HOME");
    if (home && *home) {
        int n = snprintf(out, out_size, "%s/.config/markee/scripts", home);
        return n > 0 && (size_t)n < out_size;
    }
    return false;
}

static bool valid_script_stem(const char *s, size_t len) {
    if (!s || len == 0 || len >= 64) return false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (!(isalnum(c) || c == '_' || c == '-')) return false;
    }
    return true;
}

static void prettify_stem(const char *stem, char *out, size_t out_size) {
    size_t j = 0;
    bool cap = true;
    for (size_t i = 0; stem[i] && j + 1 < out_size; i++) {
        unsigned char c = (unsigned char)stem[i];
        if (c == '_' || c == '-') {
            out[j++] = ' ';
            cap = true;
        } else {
            out[j++] = (char)(cap ? toupper(c) : c);
            cap = false;
        }
    }
    out[j] = '\0';
}

static void extract_script_title(const char *path, const char *stem, char *out, size_t out_size) {
    prettify_stem(stem, out, out_size);
    FILE *fp = fopen(path, "r");
    if (!fp) return;
    char line[256];
    for (int i = 0; i < 6 && fgets(line, (int)sizeof(line), fp); i++) {
        const char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (p[0] != '-' || p[1] != '-') continue;
        p += 2;
        while (*p == ' ' || *p == '\t') p++;
        if (strncasecmp(p, "title:", 6) != 0) continue;
        p += 6;
        while (*p == ' ' || *p == '\t') p++;
        size_t len = strlen(p);
        while (len > 0 && (p[len - 1] == '\n' || p[len - 1] == '\r' ||
                           p[len - 1] == ' ' || p[len - 1] == '\t')) {
            len--;
        }
        if (len > 0) {
            if (len >= out_size) len = out_size - 1;
            memcpy(out, p, len);
            out[len] = '\0';
        }
        break;
    }
    fclose(fp);
}

static int cmp_user_script(const void *a, const void *b) {
    const MarkeeUserScript *sa = a;
    const MarkeeUserScript *sb = b;
    return strcasecmp(sa->name, sb->name);
}

size_t programs_list_user_scripts(MarkeeUserScript *out, size_t max_out) {
    if (!out || max_out == 0) return 0;
    char dir_path[448];
    if (!programs_user_scripts_dir(dir_path, sizeof(dir_path))) return 0;
    DIR *d = opendir(dir_path);
    if (!d) return 0;

    size_t count = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL && count < max_out) {
        const char *fn = de->d_name;
        if (fn[0] == '.') continue;
        size_t flen = strlen(fn);
        if (flen <= 4 || strcasecmp(fn + flen - 4, ".lua") != 0) continue;
        size_t stem_len = flen - 4;
        if (!valid_script_stem(fn, stem_len)) continue;

        char full[512];
        int n = snprintf(full, sizeof(full), "%s/%s", dir_path, fn);
        if (n <= 0 || (size_t)n >= sizeof(full)) continue;
        struct stat st;
        if (stat(full, &st) != 0 || !S_ISREG(st.st_mode)) continue;

        MarkeeUserScript *s = &out[count++];
        memcpy(s->name, fn, stem_len);
        s->name[stem_len] = '\0';
        snprintf(s->path, sizeof(s->path), "%s", full);
        extract_script_title(full, s->name, s->title, sizeof(s->title));
    }
    closedir(d);

    if (count > 1) qsort(out, count, sizeof(out[0]), cmp_user_script);
    return count;
}

/* ---- Shared frame renderer (called on 60 Hz tick thread) ---- */

static void render_lua_frame(MarkeeDisplay *disp, uint8_t *buf, double time_sec) {
    (void)time_sec;
    pthread_mutex_lock(&g_lock);
    if (g_has_frame && g_frame && g_frame_bytes == disp->frame_bytes) {
        memcpy(buf, g_frame, g_frame_bytes);
    }
    pthread_mutex_unlock(&g_lock);
}

/* ---- Dynamic string buffer for Lua -> JSON serialization ---- */

typedef struct {
    char *data;
    size_t len;
    size_t cap;
    bool oom;
} StrBuf;

static void sb_reserve(StrBuf *sb, size_t extra) {
    if (sb->oom) return;
    if (extra > LUA_MAX_JSON_OUT || sb->len + extra + 1 > LUA_MAX_JSON_OUT) {
        sb->oom = true;
        return;
    }
    if (sb->len + extra + 1 <= sb->cap) return;
    size_t next = sb->cap ? sb->cap * 2 : 1024;
    while (next < sb->len + extra + 1) next *= 2;
    if (next > LUA_MAX_JSON_OUT) next = LUA_MAX_JSON_OUT;
    char *p = realloc(sb->data, next);
    if (!p) {
        sb->oom = true;
        return;
    }
    sb->data = p;
    sb->cap = next;
}

static void sb_append(StrBuf *sb, const char *s, size_t n) {
    sb_reserve(sb, n);
    if (sb->oom) return;
    memcpy(sb->data + sb->len, s, n);
    sb->len += n;
    sb->data[sb->len] = '\0';
}

static void sb_putc(StrBuf *sb, char c) {
    sb_append(sb, &c, 1);
}

static void sb_puts(StrBuf *sb, const char *s) {
    sb_append(sb, s, strlen(s));
}

static void sb_json_str(StrBuf *sb, const char *s, size_t n) {
    sb_putc(sb, '"');
    for (size_t i = 0; i < n && !sb->oom; i++) {
        unsigned char c = (unsigned char)s[i];
        switch (c) {
            case '"':  sb_puts(sb, "\\\""); break;
            case '\\': sb_puts(sb, "\\\\"); break;
            case '\b': sb_puts(sb, "\\b"); break;
            case '\f': sb_puts(sb, "\\f"); break;
            case '\n': sb_puts(sb, "\\n"); break;
            case '\r': sb_puts(sb, "\\r"); break;
            case '\t': sb_puts(sb, "\\t"); break;
            default:
                if (c < 0x20) {
                    char esc[8];
                    snprintf(esc, sizeof(esc), "\\u%04x", (unsigned)c);
                    sb_puts(sb, esc);
                } else {
                    sb_putc(sb, (char)c);
                }
                break;
        }
    }
    sb_putc(sb, '"');
}

static bool lua_table_is_array(lua_State *L, int idx, lua_Integer *out_len) {
    lua_Integer max_k = 0;
    lua_Integer count = 0;
    lua_pushnil(L);
    while (lua_next(L, idx) != 0) {
        lua_pop(L, 1);  /* pop value, keep key */
        if (!lua_isinteger(L, -1)) {
            lua_pop(L, 1);
            return false;
        }
        lua_Integer k = lua_tointeger(L, -1);
        if (k <= 0) {
            lua_pop(L, 1);
            return false;
        }
        if (k > max_k) max_k = k;
        count++;
    }
    if (count == 0) {
        *out_len = 0;
        return true;
    }
    if (max_k != count) return false;
    *out_len = count;
    return true;
}

static bool lua_to_json(lua_State *L, int idx, StrBuf *sb, int depth) {
    if (sb->oom || depth > LUA_MAX_JSON_DEPTH) return false;
    idx = lua_absindex(L, idx);
    int t = lua_type(L, idx);
    switch (t) {
        case LUA_TNIL:
            sb_puts(sb, "null");
            return !sb->oom;
        case LUA_TBOOLEAN:
            sb_puts(sb, lua_toboolean(L, idx) ? "true" : "false");
            return !sb->oom;
        case LUA_TNUMBER: {
            char num[64];
            if (lua_isinteger(L, idx)) {
                snprintf(num, sizeof(num), "%lld", (long long)lua_tointeger(L, idx));
            } else {
                double d = (double)lua_tonumber(L, idx);
                if (!isfinite(d)) {
                    sb_puts(sb, "null");
                    return !sb->oom;
                }
                snprintf(num, sizeof(num), "%.10g", d);
            }
            sb_puts(sb, num);
            return !sb->oom;
        }
        case LUA_TSTRING: {
            size_t len = 0;
            const char *s = lua_tolstring(L, idx, &len);
            sb_json_str(sb, s, len);
            return !sb->oom;
        }
        case LUA_TTABLE: {
            if (!lua_checkstack(L, 4)) return false;
            lua_Integer arr_len = 0;
            if (lua_table_is_array(L, idx, &arr_len)) {
                sb_putc(sb, '[');
                for (lua_Integer i = 1; i <= arr_len; i++) {
                    if (i > 1) sb_putc(sb, ',');
                    lua_rawgeti(L, idx, i);
                    bool ok = lua_to_json(L, -1, sb, depth + 1);
                    lua_pop(L, 1);
                    if (!ok) return false;
                }
                sb_putc(sb, ']');
                return !sb->oom;
            }
            sb_putc(sb, '{');
            bool first = true;
            lua_pushnil(L);
            while (lua_next(L, idx) != 0) {
                if (lua_type(L, -2) == LUA_TSTRING) {
                    if (!first) sb_putc(sb, ',');
                    first = false;
                    size_t klen = 0;
                    const char *k = lua_tolstring(L, -2, &klen);
                    sb_json_str(sb, k, klen);
                    sb_putc(sb, ':');
                    bool ok = lua_to_json(L, -1, sb, depth + 1);
                    if (!ok) {
                        lua_pop(L, 2);
                        return false;
                    }
                }
                lua_pop(L, 1);
            }
            sb_putc(sb, '}');
            return !sb->oom;
        }
        default:
            sb_puts(sb, "null");
            return !sb->oom;
    }
}

/* ---- JSON -> Lua converter (reuses src/json.c) ---- */

static bool json_push_lua(lua_State *L, const JsonValue *v, int depth) {
    if (!v || depth > LUA_MAX_JSON_DEPTH || !lua_checkstack(L, 4)) {
        lua_pushnil(L);
        return false;
    }
    switch (v->type) {
        case JSON_NULL:
            lua_pushnil(L);
            return true;
        case JSON_BOOL:
            lua_pushboolean(L, v->u.bval ? 1 : 0);
            return true;
        case JSON_NUMBER: {
            double d = v->u.nval;
            if (isfinite(d) && floor(d) == d && d >= -9007199254740992.0 && d <= 9007199254740992.0) {
                lua_pushinteger(L, (lua_Integer)d);
            } else {
                lua_pushnumber(L, d);
            }
            return true;
        }
        case JSON_STRING:
            lua_pushstring(L, v->u.sval ? v->u.sval : "");
            return true;
        case JSON_ARRAY:
            lua_createtable(L, (int)v->u.arr.count, 0);
            for (size_t i = 0; i < v->u.arr.count; i++) {
                json_push_lua(L, v->u.arr.items[i], depth + 1);
                lua_rawseti(L, -2, (lua_Integer)(i + 1));
            }
            return true;
        case JSON_OBJECT:
            lua_createtable(L, 0, (int)v->u.obj.count);
            for (size_t i = 0; i < v->u.obj.count; i++) {
                lua_pushstring(L, v->u.obj.entries[i].key);
                json_push_lua(L, v->u.obj.entries[i].value, depth + 1);
                lua_rawset(L, -3);
            }
            return true;
    }
    lua_pushnil(L);
    return false;
}

/* ---- Per-run Lua worker context ---- */

typedef struct {
    MarkeeDisplay *disp;
    MarkeeProgramOptions opts;
    int program_id;
    unsigned gen;
    char name[64];
    char title[96];
    char *code;         /* heap-owned copy of Lua source */
    size_t code_len;
    uint8_t *local_buf; /* persistent WxH RGB24 canvas for incremental draws */
    size_t frame_bytes;
    uint64_t last_event_id;
    size_t mem_used;
    bool has_prev_cpu;
    uint64_t prev_cpu_total;
    uint64_t prev_cpu_idle;
    bool has_prev_net;
    uint64_t prev_net_bytes;
    double prev_net_time;
} LuaRunCtx;

static LuaRunCtx *lua_get_ctx(lua_State *L) {
    return (LuaRunCtx *)lua_touserdata(L, lua_upvalueindex(1));
}

static bool ctx_still_running(const LuaRunCtx *ctx) {
    if (atomic_load_explicit(&g_stop_flag, memory_order_relaxed)) return false;
    return display_is_program_owned(ctx->disp, ctx->program_id);
}

static void ctx_commit_frame(LuaRunCtx *ctx) {
    pthread_mutex_lock(&g_lock);
    if (ctx->gen == g_gen && !atomic_load_explicit(&g_stop_flag, memory_order_relaxed)) {
        if (g_frame_bytes != ctx->frame_bytes) {
            free(g_frame);
            g_frame = malloc(ctx->frame_bytes);
            g_frame_bytes = g_frame ? ctx->frame_bytes : 0;
        }
        if (g_frame && g_frame_bytes == ctx->frame_bytes) {
            memcpy(g_frame, ctx->local_buf, ctx->frame_bytes);
            g_has_frame = true;
        }
        if (!g_first_frame) {
            g_first_frame = true;
            pthread_cond_broadcast(&g_cond);
        }
    }
    pthread_mutex_unlock(&g_lock);
}

static double monotonic_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

/* Applet clock: fake time under --fake-time, else monotonic. http/exec timeouts stay real. */
static double ctx_now(const LuaRunCtx *ctx) {
    return display_clock(ctx->disp, monotonic_now());
}

void programs_notify_tick(void) {
    pthread_mutex_lock(&g_lock);
    pthread_cond_broadcast(&g_cond);
    pthread_mutex_unlock(&g_lock);
}

static void add_timespec_sec(struct timespec *ts, double sec) {
    if (sec < 0.0) sec = 0.0;
    time_t whole = (time_t)sec;
    long nsec = (long)((sec - (double)whole) * 1e9);
    ts->tv_sec += whole;
    ts->tv_nsec += nsec;
    if (ts->tv_nsec >= 1000000000L) {
        ts->tv_sec += 1;
        ts->tv_nsec -= 1000000000L;
    }
}

/* Interruptible sleep returning true if still running, false if stopped/replaced. */
static bool ctx_sleep(LuaRunCtx *ctx, double seconds) {
    if (!ctx_still_running(ctx)) return false;
    if (seconds <= 0.0) return true;
    double deadline = ctx_now(ctx) + seconds;
    for (;;) {
        double rem = deadline - ctx_now(ctx);
        if (rem <= 0.0) return ctx_still_running(ctx);
        double slice = rem > 0.25 ? 0.25 : rem;

        struct timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        add_timespec_sec(&until, slice);

        pthread_mutex_lock(&g_lock);
        bool stopped = atomic_load_explicit(&g_stop_flag, memory_order_relaxed) || ctx->gen != g_gen;
        if (!stopped) {
            (void)pthread_cond_timedwait(&g_cond, &g_lock, &until);
            stopped = atomic_load_explicit(&g_stop_flag, memory_order_relaxed) || ctx->gen != g_gen;
        }
        pthread_mutex_unlock(&g_lock);

        if (stopped || !display_is_program_owned(ctx->disp, ctx->program_id)) return false;
    }
}

/* ---- Safe curl HTTPS GET helper (no shell, interruptible on shutdown) ---- */

static bool valid_https_url(const char *u) {
    if (!u || strncmp(u, "https://", 8) != 0) return false;
    size_t len = strlen(u);
    if (len <= 8 || len > 512) return false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)u[i];
        if (c <= 0x20 || c >= 0x7f) return false;
    }
    return true;
}

static bool valid_printable(const char *s, size_t max_len) {
    if (!s) return false;
    size_t len = strlen(s);
    if (len > max_len) return false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x20 || c == 0x7f) return false;
    }
    return true;
}

static bool valid_http_or_https_url(const char *u) {
    if (!u) return false;
    bool ok = (strncmp(u, "https://", 8) == 0 && u[8] != '\0') ||
              (strncmp(u, "http://", 7) == 0 && u[7] != '\0');
    if (!ok) return false;
    size_t len = strlen(u);
    if (len > 512) return false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)u[i];
        if (c <= 0x20 || c >= 0x7f) return false;
    }
    return true;
}

static char *run_process(LuaRunCtx *ctx, const char *prog, char *const argv[],
                         bool require_zero, int *out_exit_code, const char **out_err) {
    if (out_exit_code) *out_exit_code = -1;
    *out_err = NULL;
    int fds[2];
    if (pipe(fds) != 0) {
        *out_err = "pipe_failed";
        return NULL;
    }
    (void)fcntl(fds[0], F_SETFD, FD_CLOEXEC);
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, fds[1], STDOUT_FILENO);
    posix_spawn_file_actions_addclose(&fa, fds[0]);
    posix_spawn_file_actions_addclose(&fa, fds[1]);
    posix_spawn_file_actions_addopen(&fa, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_addopen(&fa, STDERR_FILENO, "/dev/null", O_WRONLY, 0);

    pid_t pid = 0;
    pthread_mutex_lock(&g_lock);
    bool stopped = atomic_load_explicit(&g_stop_flag, memory_order_relaxed) || ctx->gen != g_gen;
    int rc = stopped ? ECANCELED : posix_spawnp(&pid, prog, &fa, NULL, argv, environ);
    if (rc == 0) g_child_pid = pid;
    pthread_mutex_unlock(&g_lock);
    posix_spawn_file_actions_destroy(&fa);
    close(fds[1]);
    if (rc != 0) {
        close(fds[0]);
        *out_err = (rc == ECANCELED) ? "cancelled" : "spawn_failed";
        return NULL;
    }

    size_t cap = 16384, len = 0;
    char *out = malloc(cap);
    bool ok = out != NULL;
    while (ok) {
        if (len + 1 >= cap) {
            if (cap >= LUA_HTTP_MAX_REPLY) {
                ok = false;
                break;
            }
            char *bigger = realloc(out, cap * 2);
            if (!bigger) {
                ok = false;
                break;
            }
            out = bigger;
            cap *= 2;
        }
        ssize_t got = read(fds[0], out + len, cap - 1 - len);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) break;
        len += (size_t)got;
    }
    close(fds[0]);

    pthread_mutex_lock(&g_lock);
    g_child_pid = 0;
    bool was_stopped = atomic_load_explicit(&g_stop_flag, memory_order_relaxed) || ctx->gen != g_gen;
    pthread_mutex_unlock(&g_lock);

    if (!ok) kill(pid, SIGTERM);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    int code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    if (out_exit_code) *out_exit_code = code;
    if (!ok || was_stopped || (require_zero && code != 0)) {
        free(out);
        *out_err = was_stopped ? "cancelled" : "failed";
        return NULL;
    }
    out[len] = '\0';
    return out;
}

static char *run_curl(LuaRunCtx *ctx, char *const argv[], const char **out_err) {
    const char *perr = NULL;
    char *body = run_process(ctx, "curl", argv, true, NULL, &perr);
    if (!body) {
        if (perr && strcmp(perr, "spawn_failed") == 0) *out_err = "no_curl";
        else if (perr && strcmp(perr, "cancelled") == 0) *out_err = "cancelled";
        else *out_err = "offline";
    }
    return body;
}

/* ---- Lua `markee.*` host functions ---- */

static int l_markee_size(lua_State *L) {
    LuaRunCtx *ctx = lua_get_ctx(L);
    lua_pushinteger(L, ctx->disp->width);
    lua_pushinteger(L, ctx->disp->height);
    return 2;
}

static int l_markee_running(lua_State *L) {
    LuaRunCtx *ctx = lua_get_ctx(L);
    lua_pushboolean(L, ctx_still_running(ctx) ? 1 : 0);
    return 1;
}

static int l_markee_sleep(lua_State *L) {
    LuaRunCtx *ctx = lua_get_ctx(L);
    double sec = (double)luaL_checknumber(L, 1);
    lua_pushboolean(L, ctx_sleep(ctx, sec) ? 1 : 0);
    return 1;
}

static int l_markee_now(lua_State *L) {
    lua_pushnumber(L, ctx_now(lua_get_ctx(L)));
    return 1;
}

static int l_markee_wall_time(lua_State *L) {
    double t = display_wall_clock(lua_get_ctx(L)->disp);
    double sec = floor(t);
    lua_pushinteger(L, (lua_Integer)sec);
    lua_pushinteger(L, (lua_Integer)((t - sec) * 1e9));
    return 2;
}

static int l_markee_clear(lua_State *L) {
    LuaRunCtx *ctx = lua_get_ctx(L);
    if (!ctx_still_running(ctx)) return 0;
    uint8_t r = 0, g = 0, b = 0;
    if (!lua_isnoneornil(L, 1)) {
        const char *cs = luaL_checkstring(L, 1);
        MarkeeColor mc = {0, 0, 0};
        if (draw_parse_color_string(cs, &mc)) {
            r = mc.r;
            g = mc.g;
            b = mc.b;
        }
    }
    if (r == 0 && g == 0 && b == 0) {
        memset(ctx->local_buf, 0, ctx->frame_bytes);
    } else {
        for (size_t i = 0; i + 2 < ctx->frame_bytes; i += 3) {
            ctx->local_buf[i + 0] = r;
            ctx->local_buf[i + 1] = g;
            ctx->local_buf[i + 2] = b;
        }
    }
    ctx_commit_frame(ctx);
    return 0;
}

static int l_markee_draw(lua_State *L) {
    LuaRunCtx *ctx = lua_get_ctx(L);
    if (!ctx_still_running(ctx)) {
        lua_pushboolean(L, 0);
        lua_pushstring(L, "stopped");
        return 2;
    }

    const char *json = NULL;
    size_t json_len = 0;
    StrBuf sb = {0};

    if (lua_type(L, 1) == LUA_TSTRING) {
        json = lua_tolstring(L, 1, &json_len);
    } else if (lua_type(L, 1) == LUA_TTABLE) {
        if (!lua_to_json(L, 1, &sb, 0) || !sb.data) {
            free(sb.data);
            lua_pushboolean(L, 0);
            lua_pushstring(L, "failed to encode draw ops");
            return 2;
        }
        json = sb.data;
        json_len = sb.len;
    } else {
        return luaL_argerror(L, 1, "expected table of draw ops or JSON string");
    }

    char err[160] = {0};
    bool ok = draw_render_json_buf(ctx->disp, json, json_len, ctx->local_buf, err, sizeof(err));
    free(sb.data);
    if (!ok) {
        lua_pushboolean(L, 0);
        lua_pushstring(L, err[0] ? err : "draw failed");
        return 2;
    }
    ctx_commit_frame(ctx);
    lua_pushboolean(L, 1);
    return 1;
}

static int l_markee_frame(lua_State *L) {
    LuaRunCtx *ctx = lua_get_ctx(L);
    size_t len = 0;
    const char *data = luaL_checklstring(L, 1, &len);
    if (!ctx_still_running(ctx)) {
        lua_pushboolean(L, 0);
        lua_pushstring(L, "stopped");
        return 2;
    }
    if (len != ctx->frame_bytes) {
        lua_pushboolean(L, 0);
        lua_pushfstring(L, "expected %d RGB bytes, got %d", (int)ctx->frame_bytes, (int)len);
        return 2;
    }
    memcpy(ctx->local_buf, data, ctx->frame_bytes);
    ctx_commit_frame(ctx);
    lua_pushboolean(L, 1);
    return 1;
}

static const char *event_type_str(MarkeeEventType t) {
    switch (t) {
        case MARKEE_EVT_CLICK:  return "click";
        case MARKEE_EVT_BUTTON: return "button";
        case MARKEE_EVT_FRAME:  return "frame";
        default:                return "unknown";
    }
}

static int l_markee_events(lua_State *L) {
    LuaRunCtx *ctx = lua_get_ctx(L);
    double timeout = lua_isnoneornil(L, 1) ? 0.0 : (double)luaL_checknumber(L, 1);
    if (timeout < 0.0) timeout = 0.0;

    MarkeeEvent evs[32];
    size_t n = 0;
    double deadline = ctx_now(ctx) + timeout;

    for (;;) {
        if (!ctx_still_running(ctx)) break;
        n = display_get_events_since(ctx->disp, ctx->last_event_id, evs, 32);
        if (n > 0) {
            ctx->last_event_id = evs[n - 1].id;
            break;
        }
        double rem = deadline - ctx_now(ctx);
        if (rem <= 0.0) break;
        double slice = rem > 0.02 ? 0.02 : rem;
        if (!ctx_sleep(ctx, slice)) break;
    }

    lua_createtable(L, (int)n, 0);
    for (size_t i = 0; i < n; i++) {
        lua_createtable(L, 0, 5);
        lua_pushinteger(L, (lua_Integer)evs[i].id);
        lua_setfield(L, -2, "id");
        lua_pushstring(L, event_type_str(evs[i].type));
        lua_setfield(L, -2, "type");
        lua_pushinteger(L, evs[i].x);
        lua_setfield(L, -2, "x");
        lua_pushinteger(L, evs[i].y);
        lua_setfield(L, -2, "y");
        lua_pushstring(L, evs[i].detail);
        lua_setfield(L, -2, "detail");
        lua_rawseti(L, -2, (lua_Integer)(i + 1));
    }
    return 1;
}

static int l_markee_sound(lua_State *L) {
    const char *name = luaL_checkstring(L, 1);
    lua_Integer vol = luaL_optinteger(L, 2, 75);
    if (vol < 0) vol = 0;
    if (vol > 100) vol = 100;

    pthread_mutex_lock(&g_lock);
    MarkeeAudio *audio = g_audio;
    pthread_mutex_unlock(&g_lock);

    bool ok = false;
    if (audio) {
        int id = audio_parse_alert_id(name);
        if (id > 0) {
            ok = audio_trigger(audio, id, (uint8_t)vol);
        } else {
            const char *sys = audio_parse_system_sound(name);
            if (sys) {
                bool played = false;
                ok = audio_trigger_system(audio, sys, (uint8_t)vol, &played);
            }
        }
    }
    lua_pushboolean(L, ok ? 1 : 0);
    return 1;
}

static int l_markee_melody(lua_State *L) {
    const char *notes = luaL_checkstring(L, 1);
    lua_Integer vol = luaL_optinteger(L, 2, 75);
    if (vol < 0) vol = 0;
    if (vol > 100) vol = 100;

    pthread_mutex_lock(&g_lock);
    MarkeeAudio *audio = g_audio;
    pthread_mutex_unlock(&g_lock);

    bool ok = false;
    if (audio) {
        bool played = false;
        ok = audio_trigger_melody(audio, notes, (uint8_t)vol, &played);
    }
    lua_pushboolean(L, ok ? 1 : 0);
    return 1;
}

static int l_markee_config(lua_State *L) {
    LuaRunCtx *ctx = lua_get_ctx(L);
    lua_createtable(L, 0, 13);
    lua_pushstring(L, ctx->opts.weather_city);
    lua_setfield(L, -2, "weather_city");
    lua_pushboolean(L, ctx->opts.weather_fahrenheit ? 1 : 0);
    lua_setfield(L, -2, "weather_fahrenheit");
    lua_pushboolean(L, ctx->opts.clock_24h ? 1 : 0);
    lua_setfield(L, -2, "clock_24h");
    if (ctx->opts.has_sky_coords) {
        lua_pushnumber(L, ctx->opts.sky_lat);
        lua_setfield(L, -2, "sky_lat");
        lua_pushnumber(L, ctx->opts.sky_lon);
        lua_setfield(L, -2, "sky_lon");
    }
    lua_pushstring(L, ctx->opts.uptime_targets);
    lua_setfield(L, -2, "uptime_targets");
    lua_pushstring(L, ctx->opts.meeting_ics);
    lua_setfield(L, -2, "meeting_ics");
    lua_pushstring(L, ctx->opts.git_repo);
    lua_setfield(L, -2, "git_repo");
    lua_pushstring(L, ctx->opts.git_github);
    lua_setfield(L, -2, "git_github");
    lua_pushstring(L, ctx->opts.pr_repo);
    lua_setfield(L, -2, "pr_repo");
    lua_pushstring(L, ctx->opts.pr_number);
    lua_setfield(L, -2, "pr_number");
    lua_pushstring(L, ctx->opts.log_path);
    lua_setfield(L, -2, "log_path");
    lua_pushstring(L, ctx->opts.log_match);
    lua_setfield(L, -2, "log_match");
    return 1;
}

static int l_markee_platform(lua_State *L) {
#ifdef __APPLE__
    lua_pushstring(L, "macos");
#else
    lua_pushstring(L, "linux");
#endif
    return 1;
}

static int l_markee_notify(lua_State *L) {
    LuaRunCtx *ctx = lua_get_ctx(L);
    luaL_checktype(L, 1, LUA_TTABLE);
    if (!ctx_still_running(ctx)) {
        lua_pushboolean(L, 0);
        return 1;
    }

    lua_getfield(L, 1, "text");
    const char *text = luaL_optstring(L, -1, "");
    lua_getfield(L, 1, "color");
    const char *color = luaL_optstring(L, -1, "warmwhite");
    lua_getfield(L, 1, "bg");
    const char *bg = luaL_optstring(L, -1, "#000000");
    lua_getfield(L, 1, "border");
    const char *border = lua_isstring(L, -1) ? lua_tostring(L, -1) : NULL;
    lua_getfield(L, 1, "font");
    const char *font = luaL_optstring(L, -1, "6x8");
    lua_getfield(L, 1, "ttl");
    double ttl = luaL_optnumber(L, -1, 4.0);
    lua_getfield(L, 1, "sound");
    const char *sound = lua_isstring(L, -1) ? lua_tostring(L, -1) : NULL;
    lua_getfield(L, 1, "scroll");
    bool scroll = lua_toboolean(L, -1) != 0;
    lua_getfield(L, 1, "speed");
    double speed = luaL_optnumber(L, -1, 30.0);

    if (ttl < 0.2) ttl = 0.2;
    if (ttl > 30.0) ttl = 30.0;
    if (speed < 5.0) speed = 5.0;
    if (speed > 120.0) speed = 120.0;

    char etext[512], ecolor[64], ebg[64], efont[32], eborder[64];
    json_escape(text, etext, sizeof(etext));
    json_escape(color, ecolor, sizeof(ecolor));
    json_escape(bg, ebg, sizeof(ebg));
    json_escape(font, efont, sizeof(efont));
    if (border && *border) json_escape(border, eborder, sizeof(eborder));
    else eborder[0] = '\0';

    int w = ctx->disp->width;
    int h = ctx->disp->height;
    int y = (h >= 16) ? 4 : 1;
    char json[1024];
    int n = snprintf(json, sizeof(json), "[{\"op\":\"clear\",\"color\":\"%s\"}", ebg);
    if (eborder[0] && n > 0 && (size_t)n < sizeof(json)) {
        n += snprintf(json + n, sizeof(json) - (size_t)n,
                      ",{\"op\":\"rect\",\"x\":0,\"y\":0,\"w\":%d,\"h\":%d,\"color\":\"%s\"}",
                      w, h, eborder);
    }
    if (n > 0 && (size_t)n < sizeof(json)) {
        if (scroll) {
            n += snprintf(json + n, sizeof(json) - (size_t)n,
                          ",{\"op\":\"text\",\"y\":%d,\"text\":\"%s\",\"color\":\"%s\","
                          "\"font\":\"%s\",\"scroll\":true,\"speed\":%.1f,\"clip\":[2,1,%d,%d]}]",
                          y, etext, ecolor, efont, speed, w > 4 ? w - 4 : w, h > 2 ? h - 2 : h);
        } else {
            n += snprintf(json + n, sizeof(json) - (size_t)n,
                          ",{\"op\":\"text\",\"y\":%d,\"text\":\"%s\",\"color\":\"%s\","
                          "\"font\":\"%s\",\"align\":\"center\"}]",
                          y, etext, ecolor, efont);
        }
    }
    char err[128] = {0};
    bool ok = (n > 0 && (size_t)n < sizeof(json)) &&
              draw_exec_json_ttl(ctx->disp, json, (size_t)n, ttl, NULL, err, sizeof(err));

    if (ok && sound && *sound) {
        pthread_mutex_lock(&g_lock);
        MarkeeAudio *audio = g_audio;
        pthread_mutex_unlock(&g_lock);
        if (audio) {
            int id = audio_parse_alert_id(sound);
            if (id > 0) (void)audio_trigger(audio, id, 75);
        }
    }

    lua_pop(L, 9);
    lua_pushboolean(L, ok ? 1 : 0);
    return 1;
}

static int l_markee_sys_stats(lua_State *L) {
    LuaRunCtx *ctx = lua_get_ctx(L);
    double cpu_pct = 0.0;
    double mem_pct = 0.0;
    double net_kbps = 0.0;

#ifdef __APPLE__
    /* CPU percentage from Mach host_statistics delta. */
    host_cpu_load_info_data_t cpuinfo;
    mach_msg_type_number_t count = HOST_CPU_LOAD_INFO_COUNT;
    if (host_statistics(mach_host_self(), HOST_CPU_LOAD_INFO, (host_info_t)&cpuinfo, &count) == KERN_SUCCESS) {
        uint64_t total = (uint64_t)cpuinfo.cpu_ticks[CPU_STATE_USER] +
                         (uint64_t)cpuinfo.cpu_ticks[CPU_STATE_SYSTEM] +
                         (uint64_t)cpuinfo.cpu_ticks[CPU_STATE_IDLE] +
                         (uint64_t)cpuinfo.cpu_ticks[CPU_STATE_NICE];
        uint64_t idle = (uint64_t)cpuinfo.cpu_ticks[CPU_STATE_IDLE];
        if (ctx->has_prev_cpu && total > ctx->prev_cpu_total) {
            uint64_t dt = total - ctx->prev_cpu_total;
            uint64_t di = idle >= ctx->prev_cpu_idle ? (idle - ctx->prev_cpu_idle) : 0;
            cpu_pct = (double)(dt - di) * 100.0 / (double)dt;
        } else {
            double load[1] = {0.0};
            long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
            if (ncpu < 1) ncpu = 1;
            if (getloadavg(load, 1) == 1) cpu_pct = (load[0] / (double)ncpu) * 100.0;
        }
        ctx->prev_cpu_total = total;
        ctx->prev_cpu_idle = idle;
        ctx->has_prev_cpu = true;
    }

    /* Memory percentage from sysctl hw.memsize + Mach VM stats. */
    uint64_t total_mem = 0;
    size_t sz = sizeof(total_mem);
    if (sysctlbyname("hw.memsize", &total_mem, &sz, NULL, 0) == 0 && total_mem > 0) {
        vm_size_t page_size = 4096;
        host_page_size(mach_host_self(), &page_size);
        vm_statistics64_data_t vm;
        mach_msg_type_number_t vmc = HOST_VM_INFO64_COUNT;
        if (host_statistics64(mach_host_self(), HOST_VM_INFO64, (host_info64_t)&vm, &vmc) == KERN_SUCCESS) {
            uint64_t used_pages = (uint64_t)vm.active_count +
                                  (uint64_t)vm.wire_count +
                                  (uint64_t)vm.compressor_page_count;
            mem_pct = (double)(used_pages * (uint64_t)page_size) * 100.0 / (double)total_mem;
        }
    }

    /* Network throughput via getifaddrs() AF_LINK counters. */
    struct ifaddrs *ifap = NULL;
    if (getifaddrs(&ifap) == 0) {
        uint64_t net_total = 0;
        for (struct ifaddrs *ifa = ifap; ifa; ifa = ifa->ifa_next) {
            if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_LINK || !ifa->ifa_data) continue;
            if (ifa->ifa_name && strncmp(ifa->ifa_name, "lo", 2) == 0) continue;
            const struct if_data *d = (const struct if_data *)ifa->ifa_data;
            net_total += (uint64_t)d->ifi_ibytes + (uint64_t)d->ifi_obytes;
        }
        freeifaddrs(ifap);
        double now = monotonic_now();
        if (ctx->has_prev_net && now > ctx->prev_net_time && net_total >= ctx->prev_net_bytes) {
            net_kbps = ((double)(net_total - ctx->prev_net_bytes) / 1024.0) / (now - ctx->prev_net_time);
        }
        ctx->prev_net_bytes = net_total;
        ctx->prev_net_time = now;
        ctx->has_prev_net = true;
    }
#else
    /* Linux /proc/stat CPU delta. */
    FILE *fp = fopen("/proc/stat", "r");
    if (fp) {
        char line[256];
        if (fgets(line, (int)sizeof(line), fp)) {
            unsigned long long u = 0, ni = 0, s = 0, id = 0, io = 0, irq = 0, sirq = 0, st = 0;
            if (sscanf(line, "cpu %llu %llu %llu %llu %llu %llu %llu %llu",
                       &u, &ni, &s, &id, &io, &irq, &sirq, &st) >= 4) {
                uint64_t total = (uint64_t)(u + ni + s + id + io + irq + sirq + st);
                uint64_t idle = (uint64_t)(id + io);
                if (ctx->has_prev_cpu && total > ctx->prev_cpu_total) {
                    uint64_t dt = total - ctx->prev_cpu_total;
                    uint64_t di = idle >= ctx->prev_cpu_idle ? (idle - ctx->prev_cpu_idle) : 0;
                    cpu_pct = (double)(dt - di) * 100.0 / (double)dt;
                }
                ctx->prev_cpu_total = total;
                ctx->prev_cpu_idle = idle;
                ctx->has_prev_cpu = true;
            }
        }
        fclose(fp);
    }

    /* Linux /proc/meminfo. */
    fp = fopen("/proc/meminfo", "r");
    if (fp) {
        char line[128];
        unsigned long long mem_total = 0, mem_avail = 0, mem_free = 0;
        while (fgets(line, (int)sizeof(line), fp)) {
            unsigned long long v = 0;
            if (sscanf(line, "MemTotal: %llu kB", &v) == 1) mem_total = v;
            else if (sscanf(line, "MemAvailable: %llu kB", &v) == 1) mem_avail = v;
            else if (sscanf(line, "MemFree: %llu kB", &v) == 1) mem_free = v;
        }
        fclose(fp);
        if (mem_total > 0) {
            unsigned long long av = mem_avail ? mem_avail : mem_free;
            if (av <= mem_total) mem_pct = (double)(mem_total - av) * 100.0 / (double)mem_total;
        }
    }

    /* Linux /proc/net/dev. */
    fp = fopen("/proc/net/dev", "r");
    if (fp) {
        char line[256];
        uint64_t net_total = 0;
        int lineno = 0;
        while (fgets(line, (int)sizeof(line), fp)) {
            if (++lineno <= 2) continue;
            char *colon = strchr(line, ':');
            if (!colon) continue;
            char *p = line;
            while (*p == ' ' || *p == '\t') p++;
            if (strncmp(p, "lo:", 3) == 0) continue;
            unsigned long long rx = 0, d1 = 0, d2 = 0, d3 = 0, d4 = 0, d5 = 0, d6 = 0, d7 = 0, tx = 0;
            if (sscanf(colon + 1, "%llu %llu %llu %llu %llu %llu %llu %llu %llu",
                       &rx, &d1, &d2, &d3, &d4, &d5, &d6, &d7, &tx) == 9) {
                net_total += (uint64_t)(rx + tx);
            }
        }
        fclose(fp);
        double now = monotonic_now();
        if (ctx->has_prev_net && now > ctx->prev_net_time && net_total >= ctx->prev_net_bytes) {
            net_kbps = ((double)(net_total - ctx->prev_net_bytes) / 1024.0) / (now - ctx->prev_net_time);
        }
        ctx->prev_net_bytes = net_total;
        ctx->prev_net_time = now;
        ctx->has_prev_net = true;
    }
#endif

    if (cpu_pct < 0.0) cpu_pct = 0.0;
    if (cpu_pct > 100.0) cpu_pct = 100.0;
    if (mem_pct < 0.0) mem_pct = 0.0;
    if (mem_pct > 100.0) mem_pct = 100.0;
    if (net_kbps < 0.0) net_kbps = 0.0;

    lua_createtable(L, 0, 3);
    lua_pushnumber(L, cpu_pct);
    lua_setfield(L, -2, "cpu");
    lua_pushnumber(L, mem_pct);
    lua_setfield(L, -2, "mem");
    lua_pushnumber(L, net_kbps);
    lua_setfield(L, -2, "net_kbps");
    return 1;
}

static int l_markee_tcp_probe(lua_State *L) {
    LuaRunCtx *ctx = lua_get_ctx(L);
    const char *host = luaL_checkstring(L, 1);
    lua_Integer port = luaL_checkinteger(L, 2);
    double timeout = luaL_optnumber(L, 3, 5.0);
    if (port < 1 || port > 65535 || !valid_printable(host, 255)) {
        lua_pushboolean(L, 0);
        lua_pushnumber(L, 0.0);
        lua_pushstring(L, "invalid_target");
        return 3;
    }
    if (timeout < 0.1) timeout = 0.1;
    if (timeout > 15.0) timeout = 15.0;

    char pstr[16];
    snprintf(pstr, sizeof(pstr), "%lld", (long long)port);
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    double t0 = monotonic_now();
    struct addrinfo *res = NULL;
    if (getaddrinfo(host, pstr, &hints, &res) != 0 || !res) {
        lua_pushboolean(L, 0);
        lua_pushnumber(L, (monotonic_now() - t0) * 1000.0);
        lua_pushstring(L, "dns_failed");
        return 3;
    }

    bool ok = false;
    const char *detail = "refused";
    for (struct addrinfo *ai = res; ai && ctx_still_running(ctx); ai = ai->ai_next) {
        int fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) continue;
        int flags = fcntl(fd, F_GETFL, 0);
        if (flags >= 0) (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
        int rc = connect(fd, ai->ai_addr, ai->ai_addrlen);
        if (rc == 0) {
            ok = true;
            detail = "open";
            close(fd);
            break;
        }
        if (errno == EINPROGRESS) {
            double deadline = t0 + timeout;
            while (ctx_still_running(ctx)) {
                double rem = deadline - monotonic_now();
                if (rem <= 0.0) {
                    detail = "timeout";
                    break;
                }
                int wait_ms = (int)(rem * 1000.0);
                if (wait_ms > 100) wait_ms = 100;
                if (wait_ms < 1) wait_ms = 1;
                struct pollfd pfd = {.fd = fd, .events = POLLOUT};
                int pr = poll(&pfd, 1, wait_ms);
                if (pr > 0) {
                    int err = 0;
                    socklen_t elen = sizeof(err);
                    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &elen) == 0 && err == 0) {
                        ok = true;
                        detail = "open";
                    }
                    break;
                }
                if (pr < 0 && errno != EINTR) break;
            }
        }
        close(fd);
        if (ok) break;
    }
    freeaddrinfo(res);
    lua_pushboolean(L, ok ? 1 : 0);
    lua_pushnumber(L, (monotonic_now() - t0) * 1000.0);
    lua_pushstring(L, detail);
    return 3;
}

static int l_markee_http_probe(lua_State *L) {
    LuaRunCtx *ctx = lua_get_ctx(L);
    const char *url = luaL_checkstring(L, 1);
    double timeout = luaL_optnumber(L, 2, 5.0);
    if (!valid_http_or_https_url(url)) {
        lua_pushboolean(L, 0);
        lua_pushnumber(L, 0.0);
        lua_pushstring(L, "invalid_url");
        return 3;
    }
    if (timeout < 0.5) timeout = 0.5;
    if (timeout > 15.0) timeout = 15.0;

    char tbuf[16];
    snprintf(tbuf, sizeof(tbuf), "%.1f", timeout);
    char *argv[] = {"curl", "-sS", "-o", "/dev/null", "-w", "%{http_code}",
                    "--proto", "=http,https", "--max-time", tbuf, "-A", "markee",
                    (char *)url, NULL};
    double t0 = monotonic_now();
    int code = -1;
    const char *err = NULL;
    char *out = run_process(ctx, "curl", argv, false, &code, &err);
    double ms = (monotonic_now() - t0) * 1000.0;
    if (!out) {
        lua_pushboolean(L, 0);
        lua_pushnumber(L, ms);
        lua_pushstring(L, err ? err : "offline");
        return 3;
    }
    int status = atoi(out);
    free(out);
    bool up = (code == 0 && status >= 200 && status < 400);
    char detail[32];
    if (status > 0) snprintf(detail, sizeof(detail), "HTTP %d", status);
    else snprintf(detail, sizeof(detail), "offline");
    lua_pushboolean(L, up ? 1 : 0);
    lua_pushnumber(L, ms);
    lua_pushstring(L, detail);
    return 3;
}

static int l_markee_read_file(lua_State *L) {
    const char *raw_path = luaL_checkstring(L, 1);
    lua_Integer offset = luaL_optinteger(L, 2, 0);
    lua_Integer max_bytes = luaL_optinteger(L, 3, (lua_Integer)LUA_HTTP_MAX_REPLY);
    if (max_bytes < 0) max_bytes = 0;
    if ((size_t)max_bytes > LUA_HTTP_MAX_REPLY) max_bytes = (lua_Integer)LUA_HTTP_MAX_REPLY;

    char path[512];
    if (raw_path[0] == '~' && (raw_path[1] == '/' || raw_path[1] == '\0')) {
        const char *home = getenv("HOME");
        if (!home || !*home) {
            lua_pushnil(L);
            lua_pushstring(L, "no_home");
            return 2;
        }
        int n = snprintf(path, sizeof(path), "%s%s", home, raw_path + 1);
        if (n <= 0 || (size_t)n >= sizeof(path)) {
            lua_pushnil(L);
            lua_pushstring(L, "path_too_long");
            return 2;
        }
    } else {
        int n = snprintf(path, sizeof(path), "%s", raw_path);
        if (n <= 0 || (size_t)n >= sizeof(path)) {
            lua_pushnil(L);
            lua_pushstring(L, "path_too_long");
            return 2;
        }
    }

    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
        lua_pushnil(L);
        lua_pushstring(L, "not_found");
        return 2;
    }
    lua_Integer fsize = (lua_Integer)st.st_size;
    lua_Integer ino = (lua_Integer)st.st_ino;
    if (offset < 0) offset = 0;
    if (offset >= fsize || max_bytes == 0) {
        lua_pushlstring(L, "", 0);
        lua_pushinteger(L, fsize);
        lua_pushinteger(L, ino);
        return 3;
    }

    FILE *fp = fopen(path, "rb");
    if (!fp) {
        lua_pushnil(L);
        lua_pushstring(L, "open_failed");
        return 2;
    }
    if (offset > 0 && fseeko(fp, (off_t)offset, SEEK_SET) != 0) {
        fclose(fp);
        lua_pushnil(L);
        lua_pushstring(L, "seek_failed");
        return 2;
    }
    size_t want = (size_t)(fsize - offset);
    if (want > (size_t)max_bytes) want = (size_t)max_bytes;
    char *buf = malloc(want ? want : 1);
    if (!buf) {
        fclose(fp);
        lua_pushnil(L);
        lua_pushstring(L, "oom");
        return 2;
    }
    size_t got = want > 0 ? fread(buf, 1, want, fp) : 0;
    fclose(fp);
    lua_pushlstring(L, buf, got);
    free(buf);
    lua_pushinteger(L, fsize);
    lua_pushinteger(L, ino);
    return 3;
}

static bool exec_tool_allowed(const char *tool) {
    return tool && (strcmp(tool, "git") == 0 || strcmp(tool, "gh") == 0 ||
                    strcmp(tool, "osascript") == 0 || strcmp(tool, "playerctl") == 0);
}

static int l_markee_exec(lua_State *L) {
    LuaRunCtx *ctx = lua_get_ctx(L);
    luaL_checktype(L, 1, LUA_TTABLE);
    lua_Integer n = (lua_Integer)luaL_len(L, 1);
    if (n < 1 || n > 24) {
        lua_pushnil(L);
        lua_pushstring(L, "invalid_argv");
        return 2;
    }
    char *argv[25];
    for (lua_Integer i = 1; i <= n; i++) {
        lua_rawgeti(L, 1, i);
        if (lua_type(L, -1) != LUA_TSTRING) {
            lua_pop(L, 1);
            lua_pushnil(L);
            lua_pushstring(L, "invalid_arg");
            return 2;
        }
        size_t len = 0;
        const char *s = lua_tolstring(L, -1, &len);
        if (!s || len > 2048 || strlen(s) != len) {
            lua_pop(L, 1);
            lua_pushnil(L);
            lua_pushstring(L, "invalid_arg");
            return 2;
        }
        argv[i - 1] = (char *)s;
        lua_pop(L, 1);
    }
    argv[n] = NULL;
    if (!exec_tool_allowed(argv[0])) {
        lua_pushnil(L);
        lua_pushstring(L, "disallowed");
        return 2;
    }
    int code = -1;
    const char *err = NULL;
    char *out = run_process(ctx, argv[0], argv, false, &code, &err);
    if (!out) {
        lua_pushnil(L);
        lua_pushstring(L, err ? err : "failed");
        return 2;
    }
    lua_pushstring(L, out);
    lua_pushinteger(L, code);
    free(out);
    return 2;
}

static int l_markee_http_get(lua_State *L) {
    LuaRunCtx *ctx = lua_get_ctx(L);
    const char *url = luaL_checkstring(L, 1);
    if (!valid_https_url(url)) {
        lua_pushnil(L);
        lua_pushstring(L, "invalid_url");
        return 2;
    }

    char *param_bufs[LUA_HTTP_MAX_PARAMS];
    size_t nparams = 0;
    if (!lua_isnoneornil(L, 2)) {
        luaL_checktype(L, 2, LUA_TTABLE);
        lua_pushnil(L);
        while (lua_next(L, 2) != 0) {
            if (nparams >= LUA_HTTP_MAX_PARAMS) {
                lua_pop(L, 2);
                for (size_t i = 0; i < nparams; i++) free(param_bufs[i]);
                lua_pushnil(L);
                lua_pushstring(L, "too_many_params");
                return 2;
            }
            if (lua_type(L, -2) == LUA_TSTRING &&
                (lua_type(L, -1) == LUA_TSTRING || lua_type(L, -1) == LUA_TNUMBER)) {
                const char *k = lua_tostring(L, -2);
                lua_pushvalue(L, -1);
                const char *v = lua_tostring(L, -1);
                lua_pop(L, 1);
                if (!valid_printable(k, 64) || !valid_printable(v, 256) || strchr(k, '=') != NULL) {
                    lua_pop(L, 2);
                    for (size_t i = 0; i < nparams; i++) free(param_bufs[i]);
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_param");
                    return 2;
                }
                size_t need = strlen(k) + 1 + strlen(v) + 1;
                char *kv = malloc(need);
                if (!kv) {
                    lua_pop(L, 2);
                    for (size_t i = 0; i < nparams; i++) free(param_bufs[i]);
                    lua_pushnil(L);
                    lua_pushstring(L, "oom");
                    return 2;
                }
                snprintf(kv, need, "%s=%s", k, v);
                param_bufs[nparams++] = kv;
            }
            lua_pop(L, 1);
        }
    }

    /* Build curl argv: curl -fsS --proto =https --max-time 15 -A markee --get <url> [--data-urlencode k=v ...] */
    char *argv[12 + LUA_HTTP_MAX_PARAMS * 2];
    size_t ac = 0;
    argv[ac++] = "curl";
    argv[ac++] = "-fsS";
    argv[ac++] = "--proto";
    argv[ac++] = "=https";
    argv[ac++] = "--max-time";
    argv[ac++] = "15";
    argv[ac++] = "-A";
    argv[ac++] = "markee";
    if (nparams > 0) argv[ac++] = "--get";
    argv[ac++] = (char *)url;
    for (size_t i = 0; i < nparams; i++) {
        argv[ac++] = "--data-urlencode";
        argv[ac++] = param_bufs[i];
    }
    argv[ac] = NULL;

    const char *err = NULL;
    char *body = run_curl(ctx, argv, &err);
    for (size_t i = 0; i < nparams; i++) free(param_bufs[i]);

    if (!body) {
        lua_pushnil(L);
        lua_pushstring(L, err ? err : "offline");
        return 2;
    }
    lua_pushstring(L, body);
    free(body);
    return 1;
}

static int l_markee_json_decode(lua_State *L) {
    size_t len = 0;
    const char *s = luaL_checklstring(L, 1, &len);
    char err[128] = {0};
    JsonValue *root = json_parse(s, len, err, sizeof(err));
    if (!root) {
        lua_pushnil(L);
        lua_pushstring(L, err[0] ? err : "invalid json");
        return 2;
    }
    json_push_lua(L, root, 0);
    json_free(root);
    return 1;
}

static void hsv_unit_to_rgb(double h, double s, double v, int *r, int *g, int *b) {
    h = fmod(h, 1.0);
    if (h < 0.0) h += 1.0;
    if (s < 0.0) s = 0.0;
    if (s > 1.0) s = 1.0;
    if (v < 0.0) v = 0.0;
    if (v > 1.0) v = 1.0;
    double h6 = h * 6.0;
    int i = (int)floor(h6) % 6;
    double f = h6 - floor(h6);
    double p = v * (1.0 - s);
    double q = v * (1.0 - s * f);
    double t = v * (1.0 - s * (1.0 - f));
    double rf = 0.0, gf = 0.0, bf = 0.0;
    switch (i) {
        case 0: rf = v; gf = t; bf = p; break;
        case 1: rf = q; gf = v; bf = p; break;
        case 2: rf = p; gf = v; bf = t; break;
        case 3: rf = p; gf = q; bf = v; break;
        case 4: rf = t; gf = p; bf = v; break;
        default: rf = v; gf = p; bf = q; break;
    }
    *r = (int)lround(rf * 255.0);
    *g = (int)lround(gf * 255.0);
    *b = (int)lround(bf * 255.0);
}

static int l_markee_hsv(lua_State *L) {
    double h = (double)luaL_checknumber(L, 1);
    double s = (double)luaL_checknumber(L, 2);
    double v = (double)luaL_checknumber(L, 3);
    int r, g, b;
    hsv_unit_to_rgb(h, s, v, &r, &g, &b);
    lua_pushinteger(L, r);
    lua_pushinteger(L, g);
    lua_pushinteger(L, b);
    return 3;
}

static int l_markee_hsv_hex(lua_State *L) {
    double h = (double)luaL_checknumber(L, 1);
    double s = (double)luaL_checknumber(L, 2);
    double v = (double)luaL_checknumber(L, 3);
    int r, g, b;
    hsv_unit_to_rgb(h, s, v, &r, &g, &b);
    char buf[16];
    snprintf(buf, sizeof(buf), "#%02x%02x%02x", r, g, b);
    lua_pushstring(L, buf);
    return 1;
}

/* ---- Sandboxed Lua VM setup & worker thread ---- */

static void *lua_bounded_alloc(void *ud, void *ptr, size_t osize, size_t nsize) {
    size_t *used = ud;
    size_t old_bytes = ptr ? osize : 0;
    if (nsize == 0) {
        if (*used >= old_bytes) *used -= old_bytes;
        free(ptr);
        return NULL;
    }
    if (nsize > old_bytes) {
        size_t delta = nsize - old_bytes;
        if (delta > LUA_MEM_LIMIT || *used > LUA_MEM_LIMIT - delta) return NULL;
        *used += delta;
    } else {
        *used -= (old_bytes - nsize);
    }
    void *res = realloc(ptr, nsize);
    if (!res) {
        /* Roll back accounting on realloc failure. */
        if (nsize > old_bytes) *used -= (nsize - old_bytes);
        else *used += (old_bytes - nsize);
    }
    return res;
}

static void lua_abort_hook(lua_State *L, lua_Debug *ar) {
    (void)ar;
    if (atomic_load_explicit(&g_stop_flag, memory_order_relaxed)) {
        luaL_error(L, "__markee_stop__");
    }
}

static void lua_open_sandbox(lua_State *L, LuaRunCtx *ctx) {
    luaL_requiref(L, LUA_GNAME, luaopen_base, 1);
    lua_pop(L, 1);
    /* Remove filesystem loaders from base library. */
    lua_pushnil(L);
    lua_setglobal(L, "dofile");
    lua_pushnil(L);
    lua_setglobal(L, "loadfile");

    luaL_requiref(L, LUA_TABLIBNAME, luaopen_table, 1);
    lua_pop(L, 1);
    luaL_requiref(L, LUA_STRLIBNAME, luaopen_string, 1);
    lua_pop(L, 1);
    luaL_requiref(L, LUA_UTF8LIBNAME, luaopen_utf8, 1);
    lua_pop(L, 1);
    luaL_requiref(L, LUA_MATHLIBNAME, luaopen_math, 1);
    lua_pop(L, 1);
    luaL_requiref(L, LUA_COLIBNAME, luaopen_coroutine, 1);
    lua_pop(L, 1);

    /* Safe os subset: only time/date/difftime/clock (no execute/remove/exit/getenv). */
    luaopen_os(L);
    lua_createtable(L, 0, 4);
    static const char *const SAFE_OS[] = {"time", "date", "difftime", "clock"};
    for (size_t i = 0; i < sizeof(SAFE_OS) / sizeof(SAFE_OS[0]); i++) {
        lua_getfield(L, -2, SAFE_OS[i]);
        lua_setfield(L, -2, SAFE_OS[i]);
    }
    lua_setglobal(L, "os");
    lua_pop(L, 1);

    /* Register global `markee` module with ctx upvalue. */
    static const luaL_Reg MARKEE_FUNCS[] = {
        {"size",        l_markee_size},
        {"running",     l_markee_running},
        {"sleep",       l_markee_sleep},
        {"now",         l_markee_now},
        {"wall_time",   l_markee_wall_time},
        {"clear",       l_markee_clear},
        {"draw",        l_markee_draw},
        {"frame",       l_markee_frame},
        {"events",      l_markee_events},
        {"sound",       l_markee_sound},
        {"melody",      l_markee_melody},
        {"notify",      l_markee_notify},
        {"config",      l_markee_config},
        {"platform",    l_markee_platform},
        {"sys_stats",   l_markee_sys_stats},
        {"http_get",    l_markee_http_get},
        {"http_probe",  l_markee_http_probe},
        {"tcp_probe",   l_markee_tcp_probe},
        {"read_file",   l_markee_read_file},
        {"exec",        l_markee_exec},
        {"json_decode", l_markee_json_decode},
        {"hsv",         l_markee_hsv},
        {"hsv_hex",     l_markee_hsv_hex},
        {NULL,          NULL},
    };
    lua_createtable(L, 0, (int)(sizeof(MARKEE_FUNCS) / sizeof(MARKEE_FUNCS[0])));
    lua_pushlightuserdata(L, ctx);
    luaL_setfuncs(L, MARKEE_FUNCS, 1);
    lua_setglobal(L, "markee");
}

static void render_lua_error(LuaRunCtx *ctx, const char *msg) {
    if (!ctx_still_running(ctx)) return;
    char short_msg[32];
    size_t j = 0;
    const char *p = msg ? msg : "RUNTIME ERROR";
    /* Strip leading "[string ...]:line: " prefix if present so the error fits on the matrix. */
    const char *colon = strstr(p, ": ");
    if (colon) p = colon + 2;
    for (; *p && j + 1 < sizeof(short_msg); p++) {
        unsigned char c = (unsigned char)*p;
        if (c >= 0x20 && c < 0x7f && c != '"' && c != '\\') {
            short_msg[j++] = (char)toupper(c);
        }
    }
    short_msg[j] = '\0';
    if (!short_msg[0]) snprintf(short_msg, sizeof(short_msg), "SCRIPT ERROR");

    char ops[256];
    snprintf(ops, sizeof(ops),
             "[{\"op\":\"clear\"},"
             "{\"op\":\"text\",\"y\":1,\"text\":\"LUA ERROR\",\"font\":\"6x8\",\"color\":\"#ff4433\"},"
             "{\"op\":\"text\",\"y\":10,\"text\":\"%s\",\"font\":\"3x5\",\"color\":\"#ffb000\"}]",
             short_msg);
    char err[64];
    if (draw_render_json_buf(ctx->disp, ops, strlen(ops), ctx->local_buf, err, sizeof(err))) {
        ctx_commit_frame(ctx);
    }
}

static void *lua_worker_main(void *arg) {
    LuaRunCtx *ctx = arg;
    markee_log_debug("lua", "start %s (%zu bytes)", ctx->name, ctx->code_len);

    lua_State *L = lua_newstate(lua_bounded_alloc, &ctx->mem_used);
    if (L) {
        lua_open_sandbox(L, ctx);
        lua_sethook(L, lua_abort_hook, LUA_MASKCOUNT, 2000);

        char chunk_name[80];
        snprintf(chunk_name, sizeof(chunk_name), "@%s.lua", ctx->name);
        int status = luaL_loadbufferx(L, ctx->code, ctx->code_len, chunk_name, "t");
        if (status == LUA_OK) {
            status = lua_pcall(L, 0, 0, 0);
        }
        if (status != LUA_OK) {
            const char *err = lua_tostring(L, -1);
            if (!err || strstr(err, "__markee_stop__") == NULL) {
                fprintf(stderr, "markee lua (%s): %s\n", ctx->name, err ? err : "error");
                markee_log_debug("lua", "error %s: %s", ctx->name, err ? err : "error");
                render_lua_error(ctx, err);
            }
            lua_pop(L, 1);
        }
        markee_log_debug("lua", "exit %s", ctx->name);
        lua_close(L);
    }

    pthread_mutex_lock(&g_lock);
    if (ctx->gen == g_gen) {
        g_worker_done = true;
        pthread_cond_broadcast(&g_cond);
    }
    pthread_mutex_unlock(&g_lock);

    free(ctx->local_buf);
    free(ctx->code);
    free(ctx);
    return NULL;
}

/* Stops and joins any running Lua worker. Caller holds g_run_lock. */
static void stop_worker_locked(void) {
    pthread_mutex_lock(&g_lock);
    bool started = g_worker_started;
    atomic_store_explicit(&g_stop_flag, true, memory_order_relaxed);
    if (g_child_pid > 0) kill(g_child_pid, SIGTERM);
    pthread_cond_broadcast(&g_cond);
    pthread_mutex_unlock(&g_lock);

    if (started) pthread_join(g_worker_thread, NULL);

    pthread_mutex_lock(&g_lock);
    g_worker_started = false;
    g_worker_done = false;
    g_first_frame = false;
    g_has_frame = false;
    g_running_name[0] = '\0';
    g_running_path[0] = '\0';
    atomic_store_explicit(&g_stop_flag, false, memory_order_relaxed);
    pthread_mutex_unlock(&g_lock);
}

/* Starts a Lua script from memory. Caller holds g_run_lock and has already stopped old worker. */
static bool start_lua_locked(MarkeeDisplay *disp, int program_id, const char *name,
                             const char *title, const char *path,
                             const char *code, size_t code_len,
                             const MarkeeProgramOptions *opts) {
    LuaRunCtx *ctx = calloc(1, sizeof(*ctx));
    if (!ctx) return false;
    ctx->code = malloc(code_len + 1);
    ctx->local_buf = calloc(1, disp->frame_bytes);
    if (!ctx->code || !ctx->local_buf) {
        free(ctx->code);
        free(ctx->local_buf);
        free(ctx);
        return false;
    }
    memcpy(ctx->code, code, code_len);
    ctx->code[code_len] = '\0';
    ctx->code_len = code_len;
    ctx->disp = disp;
    ctx->program_id = program_id;
    ctx->frame_bytes = disp->frame_bytes;
    ctx->last_event_id = display_get_last_event_id(disp);
    snprintf(ctx->name, sizeof(ctx->name), "%s", name ? name : "script");
    snprintf(ctx->title, sizeof(ctx->title), "%s", title ? title : ctx->name);

    pthread_mutex_lock(&g_lock);
    ctx->opts = opts ? *opts : g_defaults;
    g_gen++;
    ctx->gen = g_gen;
    g_first_frame = false;
    g_worker_done = false;
    g_has_frame = false;
    snprintf(g_running_name, sizeof(g_running_name), "%s", ctx->name);
    snprintf(g_running_path, sizeof(g_running_path), "%s", path ? path : "");
    pthread_mutex_unlock(&g_lock);

    display_set_program(disp, program_id, render_lua_frame, ctx->title);

    pthread_mutex_lock(&g_lock);
    bool ok = pthread_create(&g_worker_thread, NULL, lua_worker_main, ctx) == 0;
    g_worker_started = ok;
    if (!ok) {
        g_running_name[0] = '\0';
        g_running_path[0] = '\0';
    }
    pthread_mutex_unlock(&g_lock);

    if (!ok) {
        free(ctx->local_buf);
        free(ctx->code);
        free(ctx);
        return false;
    }

    /* Wait briefly for the first rendered frame (typically <1 ms) so callers and tests
     * immediately see the applet's initial display without flickering black. */
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    add_timespec_sec(&until, 0.25);
    pthread_mutex_lock(&g_lock);
    while (!g_first_frame && !g_worker_done) {
        if (pthread_cond_timedwait(&g_cond, &g_lock, &until) == ETIMEDOUT) break;
    }
    pthread_mutex_unlock(&g_lock);
    return true;
}

/* ---- Running programs & scripts ---- */

bool programs_run(MarkeeDisplay *disp, int program, const MarkeeProgramOptions *opts) {
    if (!disp || program < 0 || program >= MARKEE_PROG_COUNT) return false;
    pthread_mutex_lock(&g_run_lock);
    stop_worker_locked();

    bool ok = true;
    if (program == MARKEE_PROG_DEMO) {
        display_set_program(disp, MARKEE_PROG_DEMO, NULL, "Demo animation");
    } else {
        const BuiltinLuaSource *src = &BUILTIN_LUA[program];
        ok = start_lua_locked(disp, program, PROGRAM_NAMES[program], PROGRAM_TITLES[program],
                              NULL, (const char *)src->code, src->len, opts);
    }
    pthread_mutex_unlock(&g_run_lock);
    return ok;
}

bool programs_run_file(MarkeeDisplay *disp, const char *path, const MarkeeProgramOptions *opts,
                       char *err_buf, size_t err_size) {
    if (err_buf && err_size > 0) err_buf[0] = '\0';
    if (!disp || !path || !*path) {
        if (err_buf && err_size > 0) snprintf(err_buf, err_size, "invalid script path");
        return false;
    }
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
        if (err_buf && err_size > 0) snprintf(err_buf, err_size, "script file not found");
        return false;
    }
    if (st.st_size < 0 || (size_t)st.st_size > LUA_MAX_SCRIPT_SIZE) {
        if (err_buf && err_size > 0) snprintf(err_buf, err_size, "script file too large (max 256 KB)");
        return false;
    }
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        if (err_buf && err_size > 0) snprintf(err_buf, err_size, "cannot open script file");
        return false;
    }
    size_t sz = (size_t)st.st_size;
    char *code = malloc(sz + 1);
    if (!code) {
        fclose(fp);
        if (err_buf && err_size > 0) snprintf(err_buf, err_size, "out of memory");
        return false;
    }
    size_t got = sz > 0 ? fread(code, 1, sz, fp) : 0;
    fclose(fp);
    code[got] = '\0';

    /* Derive stem & title from path. */
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    char stem[64];
    size_t blen = strlen(base);
    if (blen > 4 && strcasecmp(base + blen - 4, ".lua") == 0) blen -= 4;
    if (blen >= sizeof(stem)) blen = sizeof(stem) - 1;
    memcpy(stem, base, blen);
    stem[blen] = '\0';
    if (!stem[0]) snprintf(stem, sizeof(stem), "script");

    char title[96];
    extract_script_title(path, stem, title, sizeof(title));

    pthread_mutex_lock(&g_run_lock);
    stop_worker_locked();
    bool ok = start_lua_locked(disp, MARKEE_PROG_SCRIPT, stem, title, path, code, got, opts);
    pthread_mutex_unlock(&g_run_lock);
    free(code);

    if (!ok && err_buf && err_size > 0) {
        snprintf(err_buf, err_size, "failed to start Lua script");
    }
    return ok;
}

bool programs_run_name(MarkeeDisplay *disp, const char *name, const MarkeeProgramOptions *opts,
                       char *err_buf, size_t err_size) {
    if (err_buf && err_size > 0) err_buf[0] = '\0';
    if (!disp || !name || !*name) {
        if (err_buf && err_size > 0) snprintf(err_buf, err_size, "missing app name");
        return false;
    }
    int prog = programs_parse(name);
    if (prog >= 0) {
        return programs_run(disp, prog, opts);
    }
    /* Otherwise check ~/.config/markee/scripts/<name>.lua (strict stem validation). */
    size_t nlen = strlen(name);
    if (nlen > 4 && strcasecmp(name + nlen - 4, ".lua") == 0) nlen -= 4;
    if (!valid_script_stem(name, nlen)) {
        if (err_buf && err_size > 0) snprintf(err_buf, err_size, "unknown app '%s'", name);
        return false;
    }
    char dir[448];
    if (!programs_user_scripts_dir(dir, sizeof(dir))) {
        if (err_buf && err_size > 0) snprintf(err_buf, err_size, "unknown app '%s'", name);
        return false;
    }
    char stem[64];
    memcpy(stem, name, nlen);
    stem[nlen] = '\0';
    char full[512];
    int n = snprintf(full, sizeof(full), "%s/%s.lua", dir, stem);
    if (n <= 0 || (size_t)n >= sizeof(full)) {
        if (err_buf && err_size > 0) snprintf(err_buf, err_size, "unknown app '%s'", name);
        return false;
    }
    return programs_run_file(disp, full, opts, err_buf, err_size);
}

void programs_shutdown(void) {
    pthread_mutex_lock(&g_run_lock);
    stop_worker_locked();
    pthread_mutex_lock(&g_lock);
    free(g_frame);
    g_frame = NULL;
    g_frame_bytes = 0;
    pthread_mutex_unlock(&g_lock);
    pthread_mutex_unlock(&g_run_lock);
}
