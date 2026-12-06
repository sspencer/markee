#define _POSIX_C_SOURCE 200809L

#include "programs.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "draw.h"
#include "json.h"

extern char **environ;

static const char *const PROGRAM_NAMES[MARKEE_PROG_COUNT] = {"demo", "clock", "weather"};
static const char *const PROGRAM_TITLES[MARKEE_PROG_COUNT] = {"Demo Animation", "LED Clock", "Weather"};

/* g_lock guards everything below it. Lock order: g_lock may be taken inside nothing else, and
 * disp->lock is never taken while holding g_lock. */
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cond = PTHREAD_COND_INITIALIZER;
static MarkeeProgramOptions g_defaults;
static MarkeeProgramOptions g_opts;  /* options of the program that is running */

/* Serializes programs_run()/programs_shutdown() so only one caller joins the weather thread. */
static pthread_mutex_t g_run_lock = PTHREAD_MUTEX_INITIALIZER;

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

/* ---- Draw-op builder: programs describe each frame with /draw ops ---- */

typedef struct {
    char s[8192];
    size_t n;
    bool full;
} Ops;

static void ops_raw(Ops *o, const char *fmt, ...) {
    if (o->full) return;
    va_list ap;
    va_start(ap, fmt);
    int k = vsnprintf(o->s + o->n, sizeof(o->s) - o->n, fmt, ap);
    va_end(ap);
    if (k < 0 || (size_t)k >= sizeof(o->s) - o->n) {
        o->full = true;
        return;
    }
    o->n += (size_t)k;
}

static void ops_rect(Ops *o, int x, int y, int w, int h, uint32_t rgb) {
    ops_raw(o, "%s{\"op\":\"rect\",\"x\":%d,\"y\":%d,\"w\":%d,\"h\":%d,\"fill\":\"#%06x\"}",
            o->n > 1 ? "," : "", x, y, w, h, (unsigned)rgb);
}

static void ops_oval(Ops *o, int x, int y, int w, int h, uint32_t rgb) {
    ops_raw(o, "%s{\"op\":\"oval\",\"x\":%d,\"y\":%d,\"w\":%d,\"h\":%d,\"fill\":\"#%06x\"}",
            o->n > 1 ? "," : "", x, y, w, h, (unsigned)rgb);
}

static void ops_line(Ops *o, int x1, int y1, int x2, int y2, uint32_t rgb) {
    ops_raw(o, "%s{\"op\":\"line\",\"x1\":%d,\"y1\":%d,\"x2\":%d,\"y2\":%d,\"color\":\"#%06x\"}",
            o->n > 1 ? "," : "", x1, y1, x2, y2, (unsigned)rgb);
}

/* text must not need JSON escaping (programs only pass digits, letters and spaces).
 * x < 0 centers the text on the display. */
static void ops_text(Ops *o, int x, int y, const char *text, const char *font, uint32_t rgb) {
    char xs[24] = "";
    if (x >= 0) snprintf(xs, sizeof(xs), "\"x\":%d,", x);
    ops_raw(o, "%s{\"op\":\"text\",%s\"y\":%d,\"text\":\"%s\",\"font\":\"%s\",\"color\":\"#%06x\"}",
            o->n > 1 ? "," : "", xs, y, text, font, (unsigned)rgb);
}

static void ops_render(MarkeeDisplay *disp, Ops *o, uint8_t *buf) {
    ops_raw(o, "]");
    if (o->full) return;
    char err[128];
    (void)draw_render_json_buf(disp, o->s, o->n, buf, err, sizeof(err));
}

/* ---- LED clock (port of examples/led_clock.py) ---- */

static const uint32_t CLOCK_COLORS[] = {0xff2a1a, 0x22ff44, 0xffb000, 0x2a7dff, 0xd8dce0};
#define CLOCK_COLOR_COUNT ((int)(sizeof(CLOCK_COLORS) / sizeof(CLOCK_COLORS[0])))
/* Segments a..g lit for each digit; index 10 is a blank (12-hour leading space). */
static const char *const CLOCK_DIGITS[11] = {"abcdef", "bc", "abdeg", "abcdg", "bcfg", "acdfg",
                                             "acdefg", "abc", "abcdefg", "abcdfg", ""};

static int g_clock_color;
static uint64_t g_clock_since;  /* last event id seen; clicks and button presses change color */

static uint32_t dim_rgb(uint32_t c, double k) {
    uint32_t r = (uint32_t)lround(((c >> 16) & 0xff) * k);
    uint32_t g = (uint32_t)lround(((c >> 8) & 0xff) * k);
    uint32_t b = (uint32_t)lround((c & 0xff) * k);
    return (r << 16) | (g << 8) | b;
}

static void clock_digit(Ops *o, int x, int dw, int dh, int t, int digit, uint32_t on, uint32_t off) {
    int m = (dh - t) / 2;
    const struct { char name; int x, y, w, h; } seg[7] = {
        {'a', x + t, 0, dw - 2 * t, t},
        {'g', x + t, m, dw - 2 * t, t},
        {'d', x + t, dh - t, dw - 2 * t, t},
        {'f', x, t, t, m - t},
        {'b', x + dw - t, t, t, m - t},
        {'e', x, m + t, t, dh - 2 * t - m},
        {'c', x + dw - t, m + t, t, dh - 2 * t - m},
    };
    for (int i = 0; i < 7; i++) {
        bool lit = strchr(CLOCK_DIGITS[digit], seg[i].name) != NULL;
        ops_rect(o, seg[i].x, seg[i].y, seg[i].w, seg[i].h, lit ? on : off);
    }
}

static void render_clock(MarkeeDisplay *disp, uint8_t *buf, double time_sec) {
    (void)time_sec;
    pthread_mutex_lock(&g_lock);
    uint64_t since = g_clock_since;
    bool h24 = g_opts.clock_24h;
    pthread_mutex_unlock(&g_lock);

    int presses = 0;
    MarkeeEvent ev[16];
    size_t n = display_get_events_since(disp, since, ev, 16);
    for (size_t i = 0; i < n; i++) {
        since = ev[i].id;
        if ((ev[i].type == MARKEE_EVT_CLICK || ev[i].type == MARKEE_EVT_BUTTON) &&
            strcmp(ev[i].detail, "countdown_done") != 0) {
            presses++;
        }
    }
    pthread_mutex_lock(&g_lock);
    g_clock_since = since;
    g_clock_color = (g_clock_color + presses) % CLOCK_COLOR_COUNT;
    uint32_t on = CLOCK_COLORS[g_clock_color];
    pthread_mutex_unlock(&g_lock);
    uint32_t off = dim_rgb(on, 0.12);

    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    struct tm tm;
    localtime_r(&ts.tv_sec, &tm);
    bool colon_on = ts.tv_nsec < 500000000L;
    int hour = h24 ? tm.tm_hour : (tm.tm_hour % 12 ? tm.tm_hour % 12 : 12);

    const int w = disp->width, h = disp->height;
    int t = (int)lround(h / 8.0);
    if (t < 1) t = 1;
    int gap = t + 1;
    int fixed = 5 * gap + 2 * t;  /* 3 digit gaps, colon gaps, colon and PM dot */
    int dw = (w - fixed) / 4;
    if (dw > (int)lround(h * 0.65)) dw = (int)lround(h * 0.65);

    Ops o = {.n = 0};
    ops_raw(&o, "[{\"op\":\"clear\"}");
    if (dw < 3 || h < 5) {  /* too small for segments: plain text */
        char txt[16];
        snprintf(txt, sizeof(txt), "%d%s%02d", hour, colon_on ? ":" : " ", tm.tm_min);
        ops_text(&o, -1, 5, txt, "3x5", on);
        ops_render(disp, &o, buf);
        return;
    }
    int x = (w - (4 * dw + fixed)) / 2;
    int digit_x[4];
    digit_x[0] = x;
    digit_x[1] = x + dw + gap;
    int colon_x = digit_x[1] + dw + gap;
    digit_x[2] = colon_x + t + gap;
    digit_x[3] = digit_x[2] + dw + gap;
    int dot_x = digit_x[3] + dw + gap;

    int digits[4] = {hour / 10, hour % 10, tm.tm_min / 10, tm.tm_min % 10};
    if (!h24 && hour < 10) digits[0] = 10;  /* 12-hour: no leading zero */
    for (int i = 0; i < 4; i++) clock_digit(&o, digit_x[i], dw, h, t, digits[i], on, off);
    ops_rect(&o, colon_x, (int)lround(h * 0.3) - t / 2, t, t, colon_on ? on : off);
    ops_rect(&o, colon_x, (int)lround(h * 0.7) - t / 2, t, t, colon_on ? on : off);
    if (!h24) ops_rect(&o, dot_x, h - t, t, t, tm.tm_hour >= 12 ? on : off);
    ops_render(disp, &o, buf);
}

/* ---- Weather (port of examples/weather.py; data from Open-Meteo via the system curl) ---- */

#define WX_HOURS 13  /* now plus the next 12 hours */
#define WX_REFRESH_SEC 600
#define WX_RETRY_SEC 60
#define WX_MAX_REPLY (512 * 1024)

typedef struct {
    bool have;
    double temp;
    int code;
    bool day;
    double temps[WX_HOURS];
    int ntemps;
    int rain[WX_HOURS];
    int nrain;
    char status[16];  /* shown while there is no data, e.g. "LOADING" */
} Weather;

static Weather g_wx;
static MarkeeDisplay *g_wx_disp;
static pthread_t g_wx_thread;
static bool g_wx_started;
static bool g_wx_stop;
static unsigned g_wx_gen;  /* bumped on every run; a thread from an older run exits */
static pid_t g_wx_child;   /* running curl, killed on stop; 0 once it is being reaped */

static uint32_t temp_rgb(double temp, bool fahrenheit) {
    static const struct { double t; int r, g, b; } STOPS[] = {
        {-10, 80, 140, 255}, {0, 120, 220, 255}, {12, 120, 255, 140},
        {22, 255, 220, 60}, {30, 255, 140, 30}, {38, 255, 50, 30},
    };
    const int n = (int)(sizeof(STOPS) / sizeof(STOPS[0]));
    double c = fahrenheit ? (temp - 32.0) * 5.0 / 9.0 : temp;
    int r = STOPS[n - 1].r, g = STOPS[n - 1].g, b = STOPS[n - 1].b;
    if (c <= STOPS[0].t) {
        r = STOPS[0].r, g = STOPS[0].g, b = STOPS[0].b;
    } else {
        for (int i = 0; i + 1 < n; i++) {
            if (c <= STOPS[i + 1].t) {
                double f = (c - STOPS[i].t) / (STOPS[i + 1].t - STOPS[i].t);
                r = (int)lround(STOPS[i].r + (STOPS[i + 1].r - STOPS[i].r) * f);
                g = (int)lround(STOPS[i].g + (STOPS[i + 1].g - STOPS[i].g) * f);
                b = (int)lround(STOPS[i].b + (STOPS[i + 1].b - STOPS[i].b) * f);
                break;
            }
        }
    }
    return ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
}

typedef enum { WX_CLEAR, WX_PARTLY, WX_CLOUD, WX_FOG, WX_RAIN, WX_SNOW, WX_STORM } WxKind;

/* WMO weather code -> picture and label. */
static WxKind wx_condition(int code, const char **label) {
    WxKind k = WX_CLOUD;
    *label = "CLOUDY";
    if (code == 0) k = WX_CLEAR, *label = "CLEAR";
    else if (code == 1 || code == 2) k = WX_PARTLY, *label = "PARTLY";
    else if (code == 45 || code == 48) k = WX_FOG, *label = "FOG";
    else if ((code >= 51 && code <= 67) || (code >= 80 && code <= 82)) k = WX_RAIN, *label = "RAIN";
    else if ((code >= 71 && code <= 77) || code == 85 || code == 86) k = WX_SNOW, *label = "SNOW";
    else if (code >= 95) k = WX_STORM, *label = "STORM";
    return k;
}

static void wx_cloud(Ops *o, int x, int y, uint32_t c) {
    ops_oval(o, x, y + 3, 6, 5, c);
    ops_oval(o, x + 3, y, 7, 7, c);
    ops_oval(o, x + 7, y + 2, 6, 6, c);
    ops_rect(o, x + 2, y + 5, 9, 3, c);
}

static void wx_sun(Ops *o, int cx, int cy, int r) {
    static const int DIRS[8][2] = {{1, 0}, {-1, 0}, {0, 1}, {0, -1}, {1, 1}, {1, -1}, {-1, 1}, {-1, -1}};
    ops_oval(o, cx - r, cy - r, 2 * r + 1, 2 * r + 1, 0xffd23c);
    for (int i = 0; i < 8; i++) {
        int dx = DIRS[i][0], dy = DIRS[i][1];
        int d = (dx && dy) ? r + 1 : r + 2;  /* diagonals sit closer so the rays look round */
        ops_line(o, cx + dx * d, cy + dy * d, cx + dx * (d + 1), cy + dy * (d + 1), 0xffb000);
    }
}

static void wx_moon(Ops *o, int x, int y, int size) {
    ops_oval(o, x, y, size, size, 0xf0e6b0);
    ops_oval(o, x + size / 3, y - size / 5, size, size, 0x000000);
}

static void wx_picture(Ops *o, WxKind kind, bool day) {
    switch (kind) {
        case WX_CLEAR:
            if (day) wx_sun(o, 7, 7, 3);
            else wx_moon(o, 2, 2, 11);
            return;
        case WX_PARTLY:
            if (day) wx_sun(o, 10, 4, 2);
            else wx_moon(o, 7, 0, 7);
            wx_cloud(o, 0, 6, 0xc8d0dc);
            return;
        case WX_CLOUD:
            wx_cloud(o, 2, 1, 0x5a6474);
            wx_cloud(o, 0, 5, 0xc8d0dc);
            return;
        case WX_FOG: {
            static const int FOG[4][2] = {{1, 4}, {3, 7}, {0, 10}, {2, 13}};
            for (int i = 0; i < 4; i++) ops_line(o, FOG[i][0], FOG[i][1], FOG[i][0] + 10, FOG[i][1], 0x9aa4b0);
            return;
        }
        default:
            break;
    }
    wx_cloud(o, 1, 1, kind == WX_STORM ? 0x7a8494 : 0xb8c0cc);
    if (kind == WX_RAIN) {
        for (int x = 4; x <= 12; x += 4) ops_line(o, x, 11, x - 1, 14, 0x3c8cff);
    } else if (kind == WX_SNOW) {
        static const int FLAKES[6][2] = {{3, 11}, {7, 12}, {11, 11}, {5, 14}, {9, 14}, {13, 14}};
        for (int i = 0; i < 6; i++) ops_rect(o, FLAKES[i][0], FLAKES[i][1], 1, 1, 0xffffff);
    } else {
        ops_raw(o, ",{\"op\":\"polygon\",\"points\":[[9,8],[5,12],[7,12],[5,15],[10,11],[8,11],[10,8]],"
                   "\"fill\":\"#ffd23c\"}");
    }
}

static void render_weather(MarkeeDisplay *disp, uint8_t *buf, double time_sec) {
    (void)time_sec;
    pthread_mutex_lock(&g_lock);
    Weather wx = g_wx;
    bool fahrenheit = g_opts.weather_fahrenheit;
    pthread_mutex_unlock(&g_lock);

    const int w = disp->width, h = disp->height;
    Ops o = {.n = 0};
    ops_raw(&o, "[{\"op\":\"clear\"}");
    if (!wx.have) {
        ops_text(&o, -1, 1, "WEATHER", "6x8", 0xc8d0dc);
        ops_text(&o, -1, 10, wx.status, "3x5", 0x9aa4b0);
        ops_render(disp, &o, buf);
        return;
    }
    const char *label = "";
    WxKind kind = wx_condition(wx.code, &label);
    wx_picture(&o, kind, wx.day);
    char temp[16];
    snprintf(temp, sizeof(temp), "%ld%c", lround(wx.temp), fahrenheit ? 'F' : 'C');
    ops_text(&o, 17, 1, temp, "6x8", temp_rgb(wx.temp, fahrenheit));
    ops_text(&o, 17, 10, label, "3x5", 0x9aa4b0);

    /* Right: 12-hour temperature sparkline above rain-chance bars. */
    int gx = 45, gw = w - 45;
    if (gw >= 8 && wx.ntemps >= 2) {
        double hi = wx.temps[0];
        ops_raw(&o, ",{\"op\":\"sparkline\",\"values\":[");
        for (int i = 0; i < wx.ntemps; i++) {
            if (wx.temps[i] > hi) hi = wx.temps[i];
            ops_raw(&o, "%s%.1f", i ? "," : "", wx.temps[i]);
        }
        ops_raw(&o, "],\"x\":%d,\"y\":0,\"w\":%d,\"h\":%d,\"color\":\"#%06x\"}", gx, gw, h - 6,
                (unsigned)temp_rgb(hi, fahrenheit));
        ops_rect(&o, gx, h - 1, gw, 1, 0x0a1a30);
        for (int i = 0; i < wx.nrain; i++) {
            int bar = (int)lround(wx.rain[i] / 100.0 * 5.0);
            if (!bar) continue;
            int x0 = gx + i * gw / wx.nrain;
            int bw = gx + (i + 1) * gw / wx.nrain - x0 - 1;
            ops_rect(&o, x0, h - bar, bw > 1 ? bw : 1, bar, 0x3c8cff);
        }
    }
    ops_render(disp, &o, buf);
}

/* Runs curl with argv and returns its stdout (NUL-terminated, caller frees), or NULL on failure.
 * *spawn_failed is set when curl could not be started at all. */
static char *wx_curl(char *const argv[], bool *spawn_failed) {
    *spawn_failed = false;
    int fds[2];
    if (pipe(fds) != 0) return NULL;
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
    int rc = g_wx_stop ? ECANCELED : posix_spawnp(&pid, "curl", &fa, NULL, argv, environ);
    if (rc == 0) g_wx_child = pid;
    pthread_mutex_unlock(&g_lock);
    posix_spawn_file_actions_destroy(&fa);
    close(fds[1]);
    if (rc != 0) {
        close(fds[0]);
        *spawn_failed = rc != ECANCELED;
        return NULL;
    }

    size_t cap = 16384, len = 0;
    char *out = malloc(cap);
    bool ok = out != NULL;
    while (ok) {
        if (len + 1 >= cap) {
            if (cap >= WX_MAX_REPLY) {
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
    g_wx_child = 0;  /* from here on the pid may be reaped and reused, so it must not be killed */
    pthread_mutex_unlock(&g_lock);
    if (!ok) kill(pid, SIGTERM);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    if (!ok || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        free(out);
        return NULL;
    }
    out[len] = '\0';
    return out;
}

static JsonValue *wx_get_json(char *const argv[], bool *spawn_failed) {
    char *body = wx_curl(argv, spawn_failed);
    if (!body) return NULL;
    JsonValue *root = json_parse(body, strlen(body), NULL, 0);
    free(body);
    if (root && root->type != JSON_OBJECT) {
        json_free(root);
        root = NULL;
    }
    return root;
}

typedef enum { WX_OK, WX_OFFLINE, WX_NOT_FOUND, WX_NO_CURL } WxResult;

static WxResult wx_geocode(const char *city, double *lat, double *lon) {
    char name_arg[128];
    snprintf(name_arg, sizeof(name_arg), "name=%s", city);  /* curl URL-encodes the value */
    char *argv[] = {"curl", "-fsS", "--proto", "=https", "--max-time", "15", "-A", "markee",
                    "--get", "https://geocoding-api.open-meteo.com/v1/search",
                    "--data-urlencode", name_arg, "-d", "count=1", "-d", "language=en",
                    "-d", "format=json", NULL};
    bool spawn_failed = false;
    JsonValue *root = wx_get_json(argv, &spawn_failed);
    if (!root) return spawn_failed ? WX_NO_CURL : WX_OFFLINE;
    const JsonValue *results = json_obj_get(root, "results");
    WxResult res = WX_NOT_FOUND;
    if (results && results->type == JSON_ARRAY && results->u.arr.count > 0) {
        const JsonValue *top = results->u.arr.items[0];
        if (json_as_double(json_obj_get(top, "latitude"), lat) &&
            json_as_double(json_obj_get(top, "longitude"), lon)) {
            res = WX_OK;
        }
    }
    json_free(root);
    return res;
}

static WxResult wx_fetch(double lat, double lon, bool fahrenheit, Weather *out) {
    char lat_arg[48], lon_arg[48];
    snprintf(lat_arg, sizeof(lat_arg), "latitude=%.4f", lat);
    snprintf(lon_arg, sizeof(lon_arg), "longitude=%.4f", lon);
    char *argv[] = {"curl", "-fsS", "--proto", "=https", "--max-time", "15", "-A", "markee",
                    "--get", "https://api.open-meteo.com/v1/forecast",
                    "-d", lat_arg, "-d", lon_arg, "-d", "timezone=auto", "-d", "forecast_days=2",
                    "-d", "current=temperature_2m,weather_code,is_day",
                    "-d", "hourly=temperature_2m,precipitation_probability",
                    "-d", fahrenheit ? "temperature_unit=fahrenheit" : "temperature_unit=celsius",
                    NULL};
    bool spawn_failed = false;
    JsonValue *root = wx_get_json(argv, &spawn_failed);
    if (!root) return spawn_failed ? WX_NO_CURL : WX_OFFLINE;

    WxResult res = WX_OFFLINE;
    const JsonValue *cur = json_obj_get(root, "current");
    const JsonValue *hourly = json_obj_get(root, "hourly");
    const JsonValue *times = json_obj_get(hourly, "time");
    const JsonValue *temps = json_obj_get(hourly, "temperature_2m");
    const JsonValue *rain = json_obj_get(hourly, "precipitation_probability");
    const char *now = json_as_string(json_obj_get(cur, "time"));
    double code = 0.0, is_day = 1.0;
    memset(out, 0, sizeof(*out));
    if (json_as_double(json_obj_get(cur, "temperature_2m"), &out->temp) &&
        json_as_double(json_obj_get(cur, "weather_code"), &code)) {
        (void)json_as_double(json_obj_get(cur, "is_day"), &is_day);
        out->code = code >= 0.0 && code <= 999.0 ? (int)code : 3;  /* untrusted: out of range is UB */
        out->day = is_day != 0.0;
        out->have = true;
        res = WX_OK;
        /* Hourly series start at midnight; begin at the current hour ("YYYY-MM-DDTHH:00"). */
        size_t start = 0;
        if (now && strlen(now) >= 13 && times && times->type == JSON_ARRAY) {
            for (size_t i = 0; i < times->u.arr.count; i++) {
                const char *s = json_as_string(times->u.arr.items[i]);
                if (s && strncmp(s, now, 13) == 0 && strcmp(s + 13, ":00") == 0) {
                    start = i;
                    break;
                }
            }
        }
        for (size_t i = start; temps && temps->type == JSON_ARRAY && i < temps->u.arr.count &&
                               i < start + WX_HOURS; i++) {
            double v = 0.0;
            if (json_as_double(temps->u.arr.items[i], &v)) out->temps[out->ntemps++] = v;
        }
        for (size_t i = start; rain && rain->type == JSON_ARRAY && i < rain->u.arr.count &&
                               i < start + WX_HOURS; i++) {
            double v = 0.0;
            if (!json_as_double(rain->u.arr.items[i], &v)) v = 0.0;
            out->rain[out->nrain++] = (int)(v < 0.0 ? 0.0 : v > 100.0 ? 100.0 : v);
        }
    }
    json_free(root);
    return res;
}

/* Waits up to seconds; false once this run should stop (stopped, replaced, or display taken). */
static bool wx_wait(unsigned gen, MarkeeDisplay *disp, int seconds) {
    for (int i = 0; i <= seconds; i++) {
        pthread_mutex_lock(&g_lock);
        bool stop = g_wx_stop || gen != g_wx_gen;
        if (!stop && i < seconds) {
            struct timespec until;
            clock_gettime(CLOCK_REALTIME, &until);
            until.tv_sec += 1;
            (void)pthread_cond_timedwait(&g_cond, &g_lock, &until);
            stop = g_wx_stop || gen != g_wx_gen;
        }
        pthread_mutex_unlock(&g_lock);
        if (stop || display_get_program(disp) != MARKEE_PROG_WEATHER) return false;
    }
    return true;
}

static void wx_set_status(unsigned gen, const char *status) {
    pthread_mutex_lock(&g_lock);
    if (gen == g_wx_gen) snprintf(g_wx.status, sizeof(g_wx.status), "%s", status);
    pthread_mutex_unlock(&g_lock);
}

static void *wx_thread(void *arg) {
    unsigned gen = (unsigned)(uintptr_t)arg;
    pthread_mutex_lock(&g_lock);
    MarkeeDisplay *disp = g_wx_disp;
    char city[sizeof(g_opts.weather_city)];
    snprintf(city, sizeof(city), "%s", g_opts.weather_city);
    bool fahrenheit = g_opts.weather_fahrenheit;
    pthread_mutex_unlock(&g_lock);

    double lat = 0.0, lon = 0.0;
    bool located = false;
    for (;;) {
        int wait = WX_RETRY_SEC;
        WxResult res = located ? WX_OK : wx_geocode(city, &lat, &lon);
        if (res == WX_OK) {
            located = true;
            Weather wx;
            res = wx_fetch(lat, lon, fahrenheit, &wx);
            if (res == WX_OK) {
                pthread_mutex_lock(&g_lock);
                if (gen == g_wx_gen) g_wx = wx;
                pthread_mutex_unlock(&g_lock);
                wait = WX_REFRESH_SEC;
            }
        }
        if (res == WX_NOT_FOUND) {
            wx_set_status(gen, "CITY NOT FOUND");
            wait = WX_REFRESH_SEC;
        } else if (res == WX_NO_CURL) {
            wx_set_status(gen, "NEEDS CURL");
            wait = WX_REFRESH_SEC;
        } else if (res == WX_OFFLINE) {
            wx_set_status(gen, "OFFLINE");  /* keeps showing older data if there is any */
        }
        if (!wx_wait(gen, disp, wait)) break;
    }
    return NULL;
}

/* Stops and joins the weather thread. Caller holds g_run_lock. */
static void wx_stop_thread(void) {
    pthread_mutex_lock(&g_lock);
    bool started = g_wx_started;
    g_wx_stop = true;
    if (g_wx_child > 0) kill(g_wx_child, SIGTERM);
    pthread_cond_broadcast(&g_cond);
    pthread_mutex_unlock(&g_lock);
    if (started) pthread_join(g_wx_thread, NULL);
    pthread_mutex_lock(&g_lock);
    g_wx_started = false;
    g_wx_stop = false;
    pthread_mutex_unlock(&g_lock);
}

/* ---- Running programs ---- */

bool programs_run(MarkeeDisplay *disp, int program, const MarkeeProgramOptions *opts) {
    if (!disp || program < 0 || program >= MARKEE_PROG_COUNT) return false;
    pthread_mutex_lock(&g_run_lock);
    wx_stop_thread();

    uint64_t last_event = display_get_last_event_id(disp);
    pthread_mutex_lock(&g_lock);
    g_opts = opts ? *opts : g_defaults;
    g_wx_gen++;
    unsigned gen = g_wx_gen;
    g_clock_since = last_event;  /* ignore presses from before the clock started */
    memset(&g_wx, 0, sizeof(g_wx));
    snprintf(g_wx.status, sizeof(g_wx.status), "%s", g_opts.weather_city[0] ? "LOADING" : "SET CITY");
    g_wx_disp = disp;
    bool fetch = program == MARKEE_PROG_WEATHER && g_opts.weather_city[0];
    pthread_mutex_unlock(&g_lock);

    switch (program) {
        case MARKEE_PROG_CLOCK:
            display_set_program(disp, program, render_clock, "LED clock");
            break;
        case MARKEE_PROG_WEATHER:
            display_set_program(disp, program, render_weather, "Weather");
            break;
        default:
            display_set_program(disp, MARKEE_PROG_DEMO, NULL, "Demo animation");
            break;
    }

    if (fetch) {
        pthread_mutex_lock(&g_lock);
        g_wx_started = pthread_create(&g_wx_thread, NULL, wx_thread, (void *)(uintptr_t)gen) == 0;
        if (!g_wx_started) snprintf(g_wx.status, sizeof(g_wx.status), "ERROR");
        pthread_mutex_unlock(&g_lock);
    }
    pthread_mutex_unlock(&g_run_lock);
    return true;
}

void programs_shutdown(void) {
    pthread_mutex_lock(&g_run_lock);
    wx_stop_thread();
    pthread_mutex_unlock(&g_run_lock);
}
