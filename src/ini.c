#define _POSIX_C_SOURCE 200809L

#include "ini.h"

#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "config.h"

void markee_config_defaults(MarkeeConfig *cfg) {
    if (!cfg) return;
    memset(cfg, 0, sizeof(*cfg));
    cfg->width = MARKEE_DEFAULT_WIDTH;
    cfg->height = MARKEE_DEFAULT_HEIGHT;
    cfg->zoom = MARKEE_DEFAULT_ZOOM;
    cfg->pixel_shape = MARKEE_PIXEL_SQUARE;
    cfg->mono_enabled = false;
    cfg->mono_accent = false;
    cfg->mono_color.r = 255;
    cfg->mono_color.g = 191;
    cfg->mono_color.b = 0;
    snprintf(cfg->host, sizeof(cfg->host), "%s", MARKEE_DEFAULT_HOST);
    cfg->host_set = false;
    cfg->port = MARKEE_DEFAULT_PORT;
    cfg->token[0] = '\0';
    cfg->label[0] = '\0';
    cfg->advertise = false;
    cfg->advertise_name[0] = '\0';
    cfg->override_dpi = 0.0f;
    cfg->always_on_top = false;
    cfg->borderless = false;
    cfg->has_position = false;
    cfg->center_x = false;
    cfg->center_y = false;
    cfg->from_right = false;
    cfg->from_bottom = false;
    cfg->pos_x = 0;
    cfg->pos_y = 0;
    cfg->corner = MARKEE_CORNER_CENTER;
    cfg->case_theme = MARKEE_CASE_WHITE;
    cfg->idle_dim_sec = 0.0;
    cfg->idle_brightness = 20;
    cfg->wake_on_draw = true;
    cfg->start_demo = false;
    cfg->mute = false;
    cfg->headless = false;
    cfg->save_position = false;
    cfg->tray = true;
    cfg->dock_icon = true;
    cfg->dock_icon_set = false;
    cfg->live_dock_icon = true;
    cfg->all_spaces = false;
    cfg->pin_to_desktop = false;
    cfg->hide_from_capture = false;
    cfg->click_through = false;
    cfg->snap_to_edges = true;
    cfg->global_hotkeys = false;
    cfg->dark_mode_brightness = 0;
    cfg->layer_shell = MARKEE_LAYER_OFF;
}

bool markee_config_default_path(char *out, size_t out_size) {
    if (!out || out_size == 0) return false;
    const char *xdg = getenv("XDG_CONFIG_HOME");
    if (xdg && *xdg) {
        int n = snprintf(out, out_size, "%s/markee/config.ini", xdg);
        return n > 0 && (size_t)n < out_size;
    }
    const char *home = getenv("HOME");
    if (home && *home) {
        int n = snprintf(out, out_size, "%s/.config/markee/config.ini", home);
        return n > 0 && (size_t)n < out_size;
    }
    return false;
}

bool markee_state_default_path(uint16_t port, char *out, size_t out_size) {
    if (!out || out_size == 0) return false;
    char name[32];
    if (port == MARKEE_DEFAULT_PORT || port == 0) {
        snprintf(name, sizeof(name), "state.ini");
    } else {
        snprintf(name, sizeof(name), "state-%u.ini", (unsigned)port);
    }
    const char *xdg = getenv("XDG_STATE_HOME");
    int n;
    if (xdg && *xdg == '/') {
        n = snprintf(out, out_size, "%s/markee/%s", xdg, name);
    } else {
        const char *home = getenv("HOME");
        if (!home || !*home) return false;
        n = snprintf(out, out_size, "%s/.local/state/markee/%s", home, name);
    }
    return n > 0 && (size_t)n < out_size;
}

bool markee_state_load_position(const char *path, int *pos_x, int *pos_y) {
    if (!path || !*path || !pos_x || !pos_y) return false;
    MarkeeConfig st;
    markee_config_defaults(&st);
    bool not_found = false;
    if (!markee_config_load_file(path, &st, &not_found, NULL, 0)) return false;
    if (!st.has_position || st.center_x || st.center_y || st.from_right || st.from_bottom) return false;
    *pos_x = st.pos_x;
    *pos_y = st.pos_y;
    return true;
}

static char *trim_ws(char *s) {
    while (*s && isspace((unsigned char)*s)) s++;
    size_t len = strlen(s);
    while (len > 0 && isspace((unsigned char)s[len - 1])) {
        s[--len] = '\0';
    }
    return s;
}

static bool parse_bool_val(const char *s, bool *out) {
    if (!s || !out) return false;
    if (strcasecmp(s, "true") == 0 || strcasecmp(s, "1") == 0 ||
        strcasecmp(s, "yes") == 0 || strcasecmp(s, "on") == 0) {
        *out = true;
        return true;
    }
    if (strcasecmp(s, "false") == 0 || strcasecmp(s, "0") == 0 ||
        strcasecmp(s, "no") == 0 || strcasecmp(s, "off") == 0) {
        *out = false;
        return true;
    }
    return false;
}

bool markee_parse_resolution(const char *s, int *out_w, int *out_h) {
    if (!s || !*s || !out_w || !out_h) return false;
    char *sep = NULL;
    long w = strtol(s, &sep, 10);
    if (sep == s || (*sep != 'x' && *sep != 'X')) return false;
    if (!isdigit((unsigned char)sep[1])) return false;
    char *end = NULL;
    long h = strtol(sep + 1, &end, 10);
    if (end == sep + 1 || *end != '\0') return false;
    if (w < MARKEE_MIN_DIM || w > MARKEE_MAX_DIM ||
        h < MARKEE_MIN_DIM || h > MARKEE_MAX_DIM) return false;
    *out_w = (int)w;
    *out_h = (int)h;
    return true;
}

static void strip_inline_comment(char *s) {
    bool in_quote = false;
    char qchar = '\0';
    for (char *p = s; *p; p++) {
        if (!in_quote && (*p == '"' || *p == '\'')) {
            in_quote = true;
            qchar = *p;
        } else if (in_quote && *p == qchar) {
            in_quote = false;
        } else if (!in_quote && (*p == '#' || *p == ';')) {
            /* Only treat '#' as comment if preceded by whitespace (so monochrome = #ffbf00 works!) */
            if (*p == ';' || p == s || isspace((unsigned char)p[-1])) {
                if (*p == '#' && p > s && p[-1] == '=') continue;
                /* If '#' is immediately followed by 3 or 6 hex digits and end/ws, keep as color */
                if (*p == '#') {
                    size_t h = 0;
                    while (isxdigit((unsigned char)p[1 + h])) h++;
                    if ((h == 3 || h == 6) && (p[1 + h] == '\0' || isspace((unsigned char)p[1 + h]))) {
                        continue;
                    }
                }
                *p = '\0';
                break;
            }
        }
    }
}

static void append_err(char *err_buf, size_t err_size, size_t *err_len,
                       const char *fmt, ...) {
    if (!err_buf || err_size == 0 || *err_len + 1 >= err_size) return;
    if (*err_len > 0) {
        int sep = snprintf(err_buf + *err_len, err_size - *err_len, "; ");
        if (sep > 0) {
            size_t avail = err_size - 1 - *err_len;
            *err_len += (size_t)sep < avail ? (size_t)sep : avail;
        }
        if (*err_len + 1 >= err_size) return;
    }
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(err_buf + *err_len, err_size - *err_len, fmt, ap);
    va_end(ap);
    if (n > 0) {
        size_t avail = err_size - 1 - *err_len;
        *err_len += (size_t)n < avail ? (size_t)n : avail;
    }
}

bool markee_config_parse_string(const char *text, MarkeeConfig *cfg,
                                char *err_buf, size_t err_size) {
    if (!text || !cfg) return false;
    if (err_buf && err_size > 0) err_buf[0] = '\0';

    MarkeeConfig def;
    markee_config_defaults(&def);
    bool ok = true;
    size_t err_len = 0;

    int line_no = 0;
    const char *p = text;
    while (*p) {
        line_no++;
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        if (len > 0 && p[len - 1] == '\r') len--;
        const char *line_start = p;
        p = nl ? nl + 1 : p + strlen(p);

        char line[512];
        if (len >= sizeof(line)) {
            append_err(err_buf, err_size, &err_len, "line %d: line too long", line_no);
            ok = false;
            continue;
        }
        memcpy(line, line_start, len);
        line[len] = '\0';

        char *s = trim_ws(line);
        if (*s == '\0' || *s == '#' || *s == ';') continue;
        if (*s == '[') {
            char *rb = strchr(s, ']');
            if (!rb) {
                append_err(err_buf, err_size, &err_len, "line %d: unterminated section header", line_no);
                ok = false;
            }
            continue;
        }

        char *eq = strchr(s, '=');
        if (!eq) {
            append_err(err_buf, err_size, &err_len, "line %d: expected 'key = value'", line_no);
            ok = false;
            continue;
        }
        *eq = '\0';
        char *key = trim_ws(s);
        char *val = eq + 1;
        strip_inline_comment(val);
        val = trim_ws(val);

        size_t vlen = strlen(val);
        if (vlen >= 2 && ((val[0] == '"' && val[vlen - 1] == '"') ||
                          (val[0] == '\'' && val[vlen - 1] == '\''))) {
            val[vlen - 1] = '\0';
            val++;
        }

        if (strcasecmp(key, "resolution") == 0) {
            if (!markee_parse_resolution(val, &cfg->width, &cfg->height)) {
                cfg->width = def.width;
                cfg->height = def.height;
                append_err(err_buf, err_size, &err_len,
                           "line %d: invalid resolution '%s', using default %dx%d",
                           line_no, val, def.width, def.height);
                ok = false;
            }
        } else if (strcasecmp(key, "zoom") == 0) {
            char *end = NULL;
            float z = strtof(val, &end);
            if (end == val || *end != '\0' || !(z >= MARKEE_MIN_ZOOM && z <= MARKEE_MAX_ZOOM)) {
                cfg->zoom = def.zoom;
                append_err(err_buf, err_size, &err_len,
                           "line %d: invalid zoom '%s', using default %.1f",
                           line_no, val, def.zoom);
                ok = false;
            } else {
                cfg->zoom = z;
            }
        } else if (strcasecmp(key, "shape") == 0 || strcasecmp(key, "pixel_shape") == 0) {
            if (!renderer_parse_pixel_shape(val, &cfg->pixel_shape)) {
                cfg->pixel_shape = def.pixel_shape;
                append_err(err_buf, err_size, &err_len,
                           "line %d: invalid shape '%s', using default '%s'",
                           line_no, val, renderer_pixel_shape_name(def.pixel_shape));
                ok = false;
            }
        } else if (strcasecmp(key, "monochrome") == 0 || strcasecmp(key, "mono") == 0) {
            if (*val == '\0' || strcasecmp(val, "off") == 0 || strcasecmp(val, "false") == 0 ||
                strcasecmp(val, "none") == 0) {
                cfg->mono_enabled = false;
                cfg->mono_accent = false;
            } else if (strcasecmp(val, "accent") == 0 || strcasecmp(val, "system") == 0) {
                cfg->mono_enabled = true;
                cfg->mono_accent = true;
                /* Fallback sRGB blue if the platform doesn't expose a system accent color. */
                cfg->mono_color.r = 0;
                cfg->mono_color.g = 122;
                cfg->mono_color.b = 255;
            } else if (draw_parse_color_string(val, &cfg->mono_color)) {
                cfg->mono_enabled = true;
                cfg->mono_accent = false;
            } else {
                cfg->mono_enabled = def.mono_enabled;
                cfg->mono_accent = def.mono_accent;
                cfg->mono_color = def.mono_color;
                append_err(err_buf, err_size, &err_len,
                           "line %d: invalid monochrome '%s', using default 'off'",
                           line_no, val);
                ok = false;
            }
        } else if (strcasecmp(key, "host") == 0) {
            if (*val) {
                snprintf(cfg->host, sizeof(cfg->host), "%s", val);
                cfg->host_set = true;
            }
        } else if (strcasecmp(key, "port") == 0) {
            char *end = NULL;
            long port = strtol(val, &end, 10);
            if (end == val || *end != '\0' || port < 0 || port > 65535) {
                cfg->port = def.port;
                append_err(err_buf, err_size, &err_len,
                           "line %d: invalid port '%s', using default %u",
                           line_no, val, (unsigned)def.port);
                ok = false;
            } else {
                cfg->port = (uint16_t)port;
            }
        } else if (strcasecmp(key, "token") == 0) {
            snprintf(cfg->token, sizeof(cfg->token), "%s", val);
        } else if (strcasecmp(key, "label") == 0) {
            snprintf(cfg->label, sizeof(cfg->label), "%s", val);
        } else if (strcasecmp(key, "advertise") == 0 || strcasecmp(key, "bonjour") == 0 ||
                   strcasecmp(key, "mdns") == 0) {
            bool bval = false;
            if (parse_bool_val(val, &bval)) {
                cfg->advertise = bval;
            } else if (*val) {
                cfg->advertise = true;
                snprintf(cfg->advertise_name, sizeof(cfg->advertise_name), "%s", val);
            } else {
                cfg->advertise = false;
            }
        } else if (strcasecmp(key, "advertise_name") == 0 || strcasecmp(key, "bonjour_name") == 0) {
            snprintf(cfg->advertise_name, sizeof(cfg->advertise_name), "%s", val);
        } else if (strcasecmp(key, "dpi") == 0) {
            char *end = NULL;
            float d = strtof(val, &end);
            if (end == val || *end != '\0' || !(d >= 0.0f && d <= 10000.0f)) {
                cfg->override_dpi = def.override_dpi;
                append_err(err_buf, err_size, &err_len,
                           "line %d: invalid dpi '%s', using default 0",
                           line_no, val);
                ok = false;
            } else {
                cfg->override_dpi = d;
            }
        } else if (strcasecmp(key, "always_on_top") == 0 || strcasecmp(key, "topmost") == 0) {
            if (!parse_bool_val(val, &cfg->always_on_top)) {
                cfg->always_on_top = def.always_on_top;
                append_err(err_buf, err_size, &err_len,
                           "line %d: invalid %s '%s', using default '%s'",
                           line_no, key, val, def.always_on_top ? "true" : "false");
                ok = false;
            }
        } else if (strcasecmp(key, "borderless") == 0 || strcasecmp(key, "frameless") == 0) {
            if (!parse_bool_val(val, &cfg->borderless)) {
                cfg->borderless = def.borderless;
                append_err(err_buf, err_size, &err_len,
                           "line %d: invalid %s '%s', using default '%s'",
                           line_no, key, val, def.borderless ? "true" : "false");
                ok = false;
            }
        } else if (strcasecmp(key, "position") == 0 || strcasecmp(key, "pos") == 0) {
            if (*val == '\0' || strcasecmp(val, "auto") == 0 || strcasecmp(val, "none") == 0) {
                cfg->has_position = false;
                cfg->center_x = false;
                cfg->center_y = false;
                cfg->from_right = false;
                cfg->from_bottom = false;
            } else {
                MarkeeWindowOpts tmp = {0};
                if (renderer_parse_position(val, &tmp)) {
                    cfg->has_position = tmp.has_position;
                    cfg->center_x = tmp.center_x;
                    cfg->center_y = tmp.center_y;
                    cfg->from_right = tmp.from_right;
                    cfg->from_bottom = tmp.from_bottom;
                    cfg->pos_x = tmp.pos_x;
                    cfg->pos_y = tmp.pos_y;
                    if (!tmp.has_position) cfg->corner = tmp.corner;
                } else {
                    cfg->has_position = def.has_position;
                    cfg->center_x = def.center_x;
                    cfg->center_y = def.center_y;
                    cfg->from_right = def.from_right;
                    cfg->from_bottom = def.from_bottom;
                    cfg->pos_x = def.pos_x;
                    cfg->pos_y = def.pos_y;
                    cfg->corner = def.corner;
                    append_err(err_buf, err_size, &err_len,
                               "line %d: invalid position '%s', using default 'auto'",
                               line_no, val);
                    ok = false;
                }
            }
        } else if (strcasecmp(key, "corner") == 0) {
            if (!renderer_parse_corner(val, &cfg->corner)) {
                cfg->corner = def.corner;
                cfg->has_position = def.has_position;
                cfg->center_x = def.center_x;
                cfg->center_y = def.center_y;
                cfg->from_right = def.from_right;
                cfg->from_bottom = def.from_bottom;
                append_err(err_buf, err_size, &err_len,
                           "line %d: invalid corner '%s', using default 'center'",
                           line_no, val);
                ok = false;
            } else {
                cfg->has_position = false;
                cfg->center_x = false;
                cfg->center_y = false;
                cfg->from_right = false;
                cfg->from_bottom = false;
            }
        } else if (strcasecmp(key, "case") == 0 || strcasecmp(key, "case_theme") == 0) {
            if (!renderer_parse_case_theme(val, &cfg->case_theme)) {
                cfg->case_theme = def.case_theme;
                append_err(err_buf, err_size, &err_len,
                           "line %d: invalid case theme '%s', using default '%s'",
                           line_no, val, renderer_case_theme_name(def.case_theme));
                ok = false;
            }
        } else if (strcasecmp(key, "idle_dim") == 0) {
            char *end = NULL;
            double sec = strtod(val, &end);
            if (end == val || *end != '\0' || !(sec >= 0.0 && sec <= 86400.0)) {
                cfg->idle_dim_sec = def.idle_dim_sec;
                append_err(err_buf, err_size, &err_len,
                           "line %d: invalid idle_dim '%s', using default 0",
                           line_no, val);
                ok = false;
            } else {
                cfg->idle_dim_sec = sec;
            }
        } else if (strcasecmp(key, "idle_brightness") == 0) {
            char *end = NULL;
            long b = strtol(val, &end, 10);
            if (end == val || *end != '\0' || b < 0 || b > 100) {
                cfg->idle_brightness = def.idle_brightness;
                append_err(err_buf, err_size, &err_len,
                           "line %d: invalid idle_brightness '%s', using default %u",
                           line_no, val, (unsigned)def.idle_brightness);
                ok = false;
            } else {
                cfg->idle_brightness = (uint8_t)b;
            }
        } else if (strcasecmp(key, "wake_on_draw") == 0) {
            if (!parse_bool_val(val, &cfg->wake_on_draw)) {
                cfg->wake_on_draw = def.wake_on_draw;
                append_err(err_buf, err_size, &err_len,
                           "line %d: invalid %s '%s', using default '%s'",
                           line_no, key, val, def.wake_on_draw ? "true" : "false");
                ok = false;
            }
        } else if (strcasecmp(key, "demo") == 0) {
            if (!parse_bool_val(val, &cfg->start_demo)) {
                cfg->start_demo = def.start_demo;
                append_err(err_buf, err_size, &err_len,
                           "line %d: invalid %s '%s', using default '%s'",
                           line_no, key, val, def.start_demo ? "true" : "false");
                ok = false;
            }
        } else if (strcasecmp(key, "weather_city") == 0) {
            snprintf(cfg->weather_city, sizeof(cfg->weather_city), "%s", val);
        } else if (strcasecmp(key, "weather_units") == 0) {
            if (strcasecmp(val, "f") == 0 || strcasecmp(val, "fahrenheit") == 0) {
                cfg->weather_fahrenheit = true;
            } else if (strcasecmp(val, "c") == 0 || strcasecmp(val, "celsius") == 0) {
                cfg->weather_fahrenheit = false;
            } else {
                cfg->weather_fahrenheit = def.weather_fahrenheit;
                append_err(err_buf, err_size, &err_len,
                           "line %d: invalid weather_units '%s' (use c or f), using default 'c'",
                           line_no, val);
                ok = false;
            }
        } else if (strcasecmp(key, "clock_24h") == 0) {
            if (!parse_bool_val(val, &cfg->clock_24h)) {
                cfg->clock_24h = def.clock_24h;
                append_err(err_buf, err_size, &err_len,
                           "line %d: invalid %s '%s', using default 'false'",
                           line_no, key, val);
                ok = false;
            }
        } else if (strcasecmp(key, "sky_lat") == 0) {
            char *end = NULL;
            double v = strtod(val, &end);
            if (!end || *end != '\0' || v < -90.0 || v > 90.0) {
                cfg->has_sky_lat = false;
                cfg->sky_lat = 0.0;
                append_err(err_buf, err_size, &err_len,
                           "line %d: invalid sky_lat '%s' (must be -90..90)",
                           line_no, val);
                ok = false;
            } else {
                cfg->sky_lat = v;
                cfg->has_sky_lat = true;
            }
        } else if (strcasecmp(key, "sky_lon") == 0) {
            char *end = NULL;
            double v = strtod(val, &end);
            if (!end || *end != '\0' || v < -180.0 || v > 180.0) {
                cfg->has_sky_lon = false;
                cfg->sky_lon = 0.0;
                append_err(err_buf, err_size, &err_len,
                           "line %d: invalid sky_lon '%s' (must be -180..180)",
                           line_no, val);
                ok = false;
            } else {
                cfg->sky_lon = v;
                cfg->has_sky_lon = true;
            }
        } else if (strcasecmp(key, "uptime_targets") == 0) {
            snprintf(cfg->uptime_targets, sizeof(cfg->uptime_targets), "%s", val);
        } else if (strcasecmp(key, "meeting_ics") == 0) {
            snprintf(cfg->meeting_ics, sizeof(cfg->meeting_ics), "%s", val);
        } else if (strcasecmp(key, "git_repo") == 0) {
            snprintf(cfg->git_repo, sizeof(cfg->git_repo), "%s", val);
        } else if (strcasecmp(key, "git_github") == 0) {
            snprintf(cfg->git_github, sizeof(cfg->git_github), "%s", val);
        } else if (strcasecmp(key, "pr_repo") == 0) {
            snprintf(cfg->pr_repo, sizeof(cfg->pr_repo), "%s", val);
        } else if (strcasecmp(key, "pr_number") == 0) {
            snprintf(cfg->pr_number, sizeof(cfg->pr_number), "%s", val);
        } else if (strcasecmp(key, "log_path") == 0) {
            snprintf(cfg->log_path, sizeof(cfg->log_path), "%s", val);
        } else if (strcasecmp(key, "log_match") == 0) {
            snprintf(cfg->log_match, sizeof(cfg->log_match), "%s", val);
        } else if (strcasecmp(key, "mute") == 0) {
            if (!parse_bool_val(val, &cfg->mute)) {
                cfg->mute = def.mute;
                append_err(err_buf, err_size, &err_len,
                           "line %d: invalid %s '%s', using default '%s'",
                           line_no, key, val, def.mute ? "true" : "false");
                ok = false;
            }
        } else if (strcasecmp(key, "headless") == 0) {
            if (!parse_bool_val(val, &cfg->headless)) {
                cfg->headless = def.headless;
                append_err(err_buf, err_size, &err_len,
                           "line %d: invalid %s '%s', using default '%s'",
                           line_no, key, val, def.headless ? "true" : "false");
                ok = false;
            }
        } else if (strcasecmp(key, "layer_shell") == 0 || strcasecmp(key, "layer") == 0) {
            if (!renderer_parse_layer_shell(val, &cfg->layer_shell)) {
                cfg->layer_shell = def.layer_shell;
                append_err(err_buf, err_size, &err_len,
                           "line %d: invalid layer_shell '%s' (expected off, background, bottom, top, or overlay), "
                           "using default 'off'",
                           line_no, val);
                ok = false;
            }
        } else if (strcasecmp(key, "tray") == 0) {
            if (!parse_bool_val(val, &cfg->tray)) {
                cfg->tray = def.tray;
                append_err(err_buf, err_size, &err_len,
                           "line %d: invalid %s '%s', using default '%s'",
                           line_no, key, val, def.tray ? "true" : "false");
                ok = false;
            }
        } else if (strcasecmp(key, "dock_icon") == 0 || strcasecmp(key, "dock") == 0) {
            if (!parse_bool_val(val, &cfg->dock_icon)) {
                cfg->dock_icon = def.dock_icon;
                append_err(err_buf, err_size, &err_len,
                           "line %d: invalid %s '%s', using default '%s'",
                           line_no, key, val, def.dock_icon ? "true" : "false");
                ok = false;
            } else {
                cfg->dock_icon_set = true;
            }
        } else if (strcasecmp(key, "live_dock_icon") == 0 || strcasecmp(key, "dock_preview") == 0) {
            if (!parse_bool_val(val, &cfg->live_dock_icon)) {
                cfg->live_dock_icon = def.live_dock_icon;
                append_err(err_buf, err_size, &err_len,
                           "line %d: invalid %s '%s', using default '%s'",
                           line_no, key, val, def.live_dock_icon ? "true" : "false");
                ok = false;
            }
        } else if (strcasecmp(key, "all_spaces") == 0 || strcasecmp(key, "sticky") == 0) {
            if (!parse_bool_val(val, &cfg->all_spaces)) {
                cfg->all_spaces = def.all_spaces;
                append_err(err_buf, err_size, &err_len,
                           "line %d: invalid %s '%s', using default '%s'",
                           line_no, key, val, def.all_spaces ? "true" : "false");
                ok = false;
            }
        } else if (strcasecmp(key, "pin_to_desktop") == 0 || strcasecmp(key, "desktop_widget") == 0) {
            if (!parse_bool_val(val, &cfg->pin_to_desktop)) {
                cfg->pin_to_desktop = def.pin_to_desktop;
                append_err(err_buf, err_size, &err_len,
                           "line %d: invalid %s '%s', using default '%s'",
                           line_no, key, val, def.pin_to_desktop ? "true" : "false");
                ok = false;
            }
        } else if (strcasecmp(key, "hide_from_capture") == 0 || strcasecmp(key, "privacy") == 0) {
            if (!parse_bool_val(val, &cfg->hide_from_capture)) {
                cfg->hide_from_capture = def.hide_from_capture;
                append_err(err_buf, err_size, &err_len,
                           "line %d: invalid %s '%s', using default '%s'",
                           line_no, key, val, def.hide_from_capture ? "true" : "false");
                ok = false;
            }
        } else if (strcasecmp(key, "click_through") == 0 || strcasecmp(key, "ghost") == 0) {
            if (!parse_bool_val(val, &cfg->click_through)) {
                cfg->click_through = def.click_through;
                append_err(err_buf, err_size, &err_len,
                           "line %d: invalid %s '%s', using default '%s'",
                           line_no, key, val, def.click_through ? "true" : "false");
                ok = false;
            }
        } else if (strcasecmp(key, "snap_to_edges") == 0 || strcasecmp(key, "snap") == 0) {
            if (!parse_bool_val(val, &cfg->snap_to_edges)) {
                cfg->snap_to_edges = def.snap_to_edges;
                append_err(err_buf, err_size, &err_len,
                           "line %d: invalid %s '%s', using default '%s'",
                           line_no, key, val, def.snap_to_edges ? "true" : "false");
                ok = false;
            }
        } else if (strcasecmp(key, "global_hotkeys") == 0 || strcasecmp(key, "hotkeys") == 0) {
            if (!parse_bool_val(val, &cfg->global_hotkeys)) {
                cfg->global_hotkeys = def.global_hotkeys;
                append_err(err_buf, err_size, &err_len,
                           "line %d: invalid %s '%s', using default '%s'",
                           line_no, key, val, def.global_hotkeys ? "true" : "false");
                ok = false;
            }
        } else if (strcasecmp(key, "dark_mode_brightness") == 0 || strcasecmp(key, "dark_brightness") == 0) {
            char *end = NULL;
            long b = strtol(val, &end, 10);
            if (end == val || *end != '\0' || b < 0 || b > 100) {
                cfg->dark_mode_brightness = def.dark_mode_brightness;
                append_err(err_buf, err_size, &err_len,
                           "line %d: invalid dark_mode_brightness '%s', using default 0",
                           line_no, val);
                ok = false;
            } else {
                cfg->dark_mode_brightness = (uint8_t)b;
            }
        } else if (strcasecmp(key, "save_position") == 0) {
            if (!parse_bool_val(val, &cfg->save_position)) {
                cfg->save_position = def.save_position;
                append_err(err_buf, err_size, &err_len,
                           "line %d: invalid %s '%s', using default '%s'",
                           line_no, key, val, def.save_position ? "true" : "false");
                ok = false;
            }
        } else {
            append_err(err_buf, err_size, &err_len,
                       "line %d: unknown config key '%s'", line_no, key);
            ok = false;
        }
    }

    return ok;
}

bool markee_config_load_file(const char *path, MarkeeConfig *cfg,
                             bool *out_not_found, char *err_buf, size_t err_size) {
    if (out_not_found) *out_not_found = false;
    if (!path || !*path || !cfg) return false;

    FILE *fp = fopen(path, "rb");
    if (!fp) {
        if (errno == ENOENT && out_not_found) *out_not_found = true;
        if (err_buf && err_size > 0) {
            snprintf(err_buf, err_size, "cannot open '%s': %s", path, strerror(errno));
        }
        return false;
    }

    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return false;
    }
    long sz = ftell(fp);
    if (sz < 0 || sz > 256 * 1024) {
        fclose(fp);
        if (err_buf && err_size > 0) snprintf(err_buf, err_size, "config file too large");
        return false;
    }
    rewind(fp);

    char *buf = malloc((size_t)sz + 1);
    if (!buf) {
        fclose(fp);
        return false;
    }
    size_t got = fread(buf, 1, (size_t)sz, fp);
    fclose(fp);
    buf[got] = '\0';

    bool ok = markee_config_parse_string(buf, cfg, err_buf, err_size);
    free(buf);
    return ok;
}

static void mkdir_p_parent(const char *path) {
    char tmp[1024];
    snprintf(tmp, sizeof(tmp), "%s", path);
    char *slash = strrchr(tmp, '/');
    if (!slash || slash == tmp) return;
    *slash = '\0';

    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            (void)mkdir(tmp, 0755);
            *p = '/';
        }
    }
    (void)mkdir(tmp, 0755);
}

static const char *canonical_key(const char *k) {
    static const char *const aliases[][2] = {
        {"pixel_shape", "shape"}, {"mono", "monochrome"}, {"topmost", "always_on_top"},
        {"frameless", "borderless"}, {"pos", "position"}, {"case_theme", "case"},
        {"bonjour", "advertise"}, {"mdns", "advertise"}, {"bonjour_name", "advertise_name"},
        {"layer", "layer_shell"}, {"dock", "dock_icon"}, {"sticky", "all_spaces"},
        {"desktop_widget", "pin_to_desktop"}, {"privacy", "hide_from_capture"},
        {"ghost", "click_through"}, {"snap", "snap_to_edges"}, {"hotkeys", "global_hotkeys"},
        {"dark_brightness", "dark_mode_brightness"}, {"dock_preview", "live_dock_icon"},
    };
    for (size_t i = 0; i < sizeof(aliases) / sizeof(aliases[0]); i++) {
        if (strcasecmp(k, aliases[i][0]) == 0) return aliases[i][1];
    }
    return k;
}

enum { LINE_BLANK, LINE_SECTION, LINE_KEY, LINE_OTHER };

/* Classify one raw INI line; for a section or key line, copy its name (keys canonicalised). */
static int ini_line_kind(const char *p, size_t len, char *name, size_t name_size) {
    char line[512];
    if (len >= sizeof(line)) return LINE_OTHER;
    memcpy(line, p, len);
    line[len] = '\0';
    char *s = trim_ws(line);
    if (*s == '\0') return LINE_BLANK;
    if (*s == '#' || *s == ';') return LINE_OTHER;
    if (*s == '[') {
        char *rb = strchr(s, ']');
        if (!rb) return LINE_OTHER;
        *rb = '\0';
        snprintf(name, name_size, "%s", trim_ws(s + 1));
        return LINE_SECTION;
    }
    char *eq = strchr(s, '=');
    if (!eq) return LINE_OTHER;
    *eq = '\0';
    snprintf(name, name_size, "%s", canonical_key(trim_ws(s)));
    return LINE_KEY;
}

static void write_ini_entry(FILE *out, const char *key, const char *value) {
    size_t n = strlen(value);
    bool plain = n > 0 && !isspace((unsigned char)value[0]) && !isspace((unsigned char)value[n - 1]) &&
                 !strpbrk(value, "#;\"'");
    if (plain) {
        fprintf(out, "%s = %s\n", key, value);
    } else {
        char q = strchr(value, '"') ? '\'' : '"';
        fprintf(out, "%s = %c%s%c\n", key, q, value, q);
    }
}

static bool in_key_list(const char *const *list, const char *name) {
    for (; list && *list; list++) {
        if (strcasecmp(canonical_key(*list), name) == 0) return true;
    }
    return false;
}

bool markee_config_set_key(const char *path, const char *section, const char *key,
                           const char *value, const char *const *remove_keys,
                           char *err_buf, size_t err_size) {
    if (err_buf && err_size > 0) err_buf[0] = '\0';
    if (!path || !*path || !section || !key) return false;
    key = canonical_key(key);
    if (value && strpbrk(value, "\r\n")) {
        if (err_buf && err_size > 0) snprintf(err_buf, err_size, "value must be a single line");
        return false;
    }
    if (value && strchr(value, '"') && strchr(value, '\'')) {
        if (err_buf && err_size > 0) snprintf(err_buf, err_size, "value cannot contain both single and double quotes");
        return false;
    }
    mkdir_p_parent(path);

    char *existing = NULL;
    bool had_mode = false;
    mode_t orig_mode = 0600;
    FILE *in = fopen(path, "rb");
    if (in) {
        struct stat st;
        if (fstat(fileno(in), &st) == 0) {
            had_mode = true;
            orig_mode = st.st_mode & 0777;
        }
        if (fseek(in, 0, SEEK_END) != 0) {
            fclose(in);
            return false;
        }
        long sz = ftell(in);
        if (sz < 0 || sz > 256 * 1024) {
            fclose(in);
            return false;
        }
        rewind(in);
        existing = malloc((size_t)sz + 1);
        if (!existing) {
            fclose(in);
            return false;
        }
        size_t got = fread(existing, 1, (size_t)sz, in);
        bool read_err = ferror(in) != 0 || got != (size_t)sz;
        fclose(in);
        if (read_err) {
            free(existing);
            return false;
        }
        existing[got] = '\0';
    } else if (errno != ENOENT) {
        if (err_buf && err_size > 0) snprintf(err_buf, err_size, "cannot open '%s': %s", path, strerror(errno));
        return false;
    }

    char *text = NULL;
    size_t text_len = 0;
    FILE *out = open_memstream(&text, &text_len);
    if (!out) {
        free(existing);
        return false;
    }

    /* Pass 0 finds the key and the last non-blank line of its section; pass 1 writes.
     * The first existing occurrence (under any alias) is replaced in place, later ones dropped. */
    bool found = false, placed = false;
    size_t insert_after = 0;
    for (int pass = 0; pass < 2; pass++) {
        char cur[64] = "";
        size_t idx = 0;
        for (const char *p = existing ? existing : ""; *p; idx++) {
            const char *nl = strchr(p, '\n');
            size_t raw_len = nl ? (size_t)(nl - p) : strlen(p);
            char name[64] = "";
            int kind = ini_line_kind(p, raw_len, name, sizeof(name));
            bool drop = false;
            if (kind == LINE_SECTION) {
                snprintf(cur, sizeof(cur), "%s", name);
            } else if (kind == LINE_KEY && strcasecmp(name, key) == 0) {
                found = true;
                if (pass == 1 && value && !placed) {
                    write_ini_entry(out, key, value);
                    placed = true;
                }
                drop = true;
            } else if (kind == LINE_KEY && in_key_list(remove_keys, name)) {
                drop = true;
            }
            if (pass == 0 && !drop && kind != LINE_BLANK && strcasecmp(cur, section) == 0) {
                insert_after = idx + 1;
            }
            if (pass == 1 && !drop) {
                fwrite(p, 1, raw_len, out);
                fputc('\n', out);
                if (value && !found && !placed && idx + 1 == insert_after) {
                    write_ini_entry(out, key, value);
                    placed = true;
                }
            }
            p = nl ? nl + 1 : p + raw_len;
        }
    }
    if (value && !placed) {
        if (existing && *existing) fputc('\n', out);
        fprintf(out, "[%s]\n", section);
        write_ini_entry(out, key, value);
    }
    if (fclose(out) != 0) {
        free(text);
        free(existing);
        return false;
    }

    /* Refuse an edit that turns a valid file invalid; a file that already had errors stays editable. */
    MarkeeConfig check;
    markee_config_defaults(&check);
    bool old_ok = !existing || markee_config_parse_string(existing, &check, NULL, 0);
    markee_config_defaults(&check);
    bool new_ok = markee_config_parse_string(text, &check, err_buf, err_size);
    free(existing);
    if (!new_ok && old_ok) {
        free(text);
        return false;
    }
    if (err_buf && err_size > 0) err_buf[0] = '\0';

    char tmp_path[1100];
    int tn = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.XXXXXX", path);
    if (tn <= 0 || (size_t)tn >= sizeof(tmp_path)) {
        free(text);
        return false;
    }
    int tfd = mkstemp(tmp_path);
    if (tfd < 0) {
        free(text);
        return false;
    }
    (void)fchmod(tfd, had_mode ? orig_mode : 0600);
    size_t off = 0;
    bool write_ok = true;
    while (off < text_len) {
        ssize_t w = write(tfd, text + off, text_len - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            write_ok = false;
            break;
        }
        off += (size_t)w;
    }
    free(text);
    if (close(tfd) != 0) write_ok = false;
    if (!write_ok || rename(tmp_path, path) != 0) {
        unlink(tmp_path);
        if (err_buf && err_size > 0) snprintf(err_buf, err_size, "cannot write '%s'", path);
        return false;
    }
    return true;
}

bool markee_config_save_position(const char *path, int pos_x, int pos_y) {
    char val[32];
    snprintf(val, sizeof(val), "%d,%d", pos_x, pos_y);
    const char *drop_corner[] = {"corner", NULL};
    return markee_config_set_key(path, "window", "position", val, drop_corner, NULL, 0);
}
