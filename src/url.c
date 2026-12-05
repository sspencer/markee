#include "url.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "cli.h"
#include "json.h"

static void set_err(char *buf, size_t size, const char *msg) {
    if (buf && size > 0) snprintf(buf, size, "%s", msg ? msg : "invalid URL");
}

/* Truncating copy; snprintf("%s") here trips gcc -Wformat-truncation under -Werror. */
static void copy_trunc(char *dst, size_t size, const char *src) {
    size_t n = strlen(src);
    if (n >= size) n = size - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* Percent-decode src[0..src_len) into dst[0..dst_size). Rejects NUL bytes (%00). */
static bool pct_decode(const char *src, size_t src_len, bool plus_is_space,
                       char *dst, size_t dst_size) {
    if (!dst || dst_size == 0) return false;
    size_t o = 0;
    for (size_t i = 0; i < src_len; i++) {
        char c = src[i];
        if (c == '+' && plus_is_space) {
            c = ' ';
        } else if (c == '%') {
            if (i + 2 >= src_len) return false;
            int hi = hex_val(src[i + 1]);
            int lo = hex_val(src[i + 2]);
            if (hi < 0 || lo < 0) return false;
            int byte = (hi << 4) | lo;
            if (byte == 0) return false;
            c = (char)byte;
            i += 2;
        }
        if (o + 1 >= dst_size) return false;
        dst[o++] = c;
    }
    dst[o] = '\0';
    return true;
}

/* Look up query parameter `want` (case-insensitive) in query[0..qlen) and decode into out. */
static bool query_param(const char *query, size_t qlen, const char *want,
                        char *out, size_t out_size) {
    if (!query || qlen == 0 || !want) return false;
    size_t want_len = strlen(want);
    size_t pos = 0;
    while (pos < qlen) {
        size_t end = pos;
        while (end < qlen && query[end] != '&') end++;
        size_t eq = pos;
        while (eq < end && query[eq] != '=') eq++;
        if (eq - pos == want_len && strncasecmp(query + pos, want, want_len) == 0) {
            const char *v = (eq < end) ? query + eq + 1 : "";
            size_t vlen = (eq < end) ? (end - eq - 1) : 0;
            return pct_decode(v, vlen, true, out, out_size);
        }
        pos = end + 1;
    }
    return false;
}

static bool parse_bool_param(const char *s, bool *out) {
    if (!s || !*s || !out) return false;
    if (strcasecmp(s, "true") == 0 || strcmp(s, "1") == 0 ||
        strcasecmp(s, "yes") == 0 || strcasecmp(s, "on") == 0) {
        *out = true;
        return true;
    }
    if (strcasecmp(s, "false") == 0 || strcmp(s, "0") == 0 ||
        strcasecmp(s, "no") == 0 || strcasecmp(s, "off") == 0) {
        *out = false;
        return true;
    }
    return false;
}

static bool trigger_sound_param(MarkeeAudio *audio, const char *sound, uint8_t volume,
                                char *err_buf, size_t err_size) {
    if (!sound || !*sound) return true;
    int id = audio_parse_alert_id(sound);
    if (id > 0) {
        if (audio) audio_trigger(audio, id, volume);
        return true;
    }
    if (audio_parse_system_sound(sound) != NULL) {
        if (audio) (void)audio_trigger_system(audio, sound, volume, NULL);
        return true;
    }
    if (audio) {
        if (!audio_trigger_melody(audio, sound, volume, NULL)) {
            set_err(err_buf, err_size, "invalid sound or melody");
            return false;
        }
        return true;
    }
    set_err(err_buf, err_size, "invalid sound");
    return false;
}

bool markee_url_dispatch(const char *url, const MarkeeUrlTarget *target,
                         char *err_buf, size_t err_size) {
    if (err_buf && err_size > 0) err_buf[0] = '\0';
    if (!url || !target || !target->display) {
        set_err(err_buf, err_size, "missing URL or display");
        return false;
    }
    if (strncasecmp(url, "markee://", 9) != 0) {
        set_err(err_buf, err_size, "expected markee:// scheme");
        return false;
    }

    const char *p = url + 9;
    const char *frag = strchr(p, '#');
    const char *end = frag ? frag : p + strlen(p);
    const char *qmark = memchr(p, '?', (size_t)(end - p));
    const char *authority_end = qmark ? qmark : end;
    const char *slash = memchr(p, '/', (size_t)(authority_end - p));
    const char *action_end = slash ? slash : authority_end;

    size_t action_len = (size_t)(action_end - p);
    if (action_len == 0 || action_len >= 32) {
        set_err(err_buf, err_size, "missing or invalid action");
        return false;
    }
    char action[32];
    memcpy(action, p, action_len);
    action[action_len] = '\0';

    char path_arg[256] = {0};
    if (slash && slash + 1 < authority_end) {
        size_t plen = (size_t)(authority_end - (slash + 1));
        while (plen > 0 && slash[plen] == '/') plen--;
        if (plen > 0 && !pct_decode(slash + 1, plen, false, path_arg, sizeof(path_arg))) {
            set_err(err_buf, err_size, "invalid path encoding");
            return false;
        }
    }

    const char *query = qmark ? qmark + 1 : "";
    size_t qlen = qmark ? (size_t)(end - (qmark + 1)) : 0;

    if (strcasecmp(action, "clear") == 0) {
        display_clear(target->display, true);
        return true;
    }

    if (strcasecmp(action, "demo") == 0) {
        char val[16] = {0};
        if (query_param(query, qlen, "active", val, sizeof(val)) ||
            query_param(query, qlen, "value", val, sizeof(val)) ||
            path_arg[0]) {
            const char *v = val[0] ? val : path_arg;
            bool on = false;
            if (strcasecmp(v, "toggle") == 0) {
                on = !display_is_demo_active(target->display);
            } else if (!parse_bool_param(v, &on)) {
                set_err(err_buf, err_size, "demo expects true, false, or toggle");
                return false;
            }
            display_set_demo(target->display, on);
        } else {
            display_set_demo(target->display, !display_is_demo_active(target->display));
        }
        return true;
    }

    if (strcasecmp(action, "brightness") == 0) {
        char val[16] = {0};
        if (!query_param(query, qlen, "value", val, sizeof(val))) {
            copy_trunc(val, sizeof(val), path_arg);
        }
        char *ep = NULL;
        long b = strtol(val, &ep, 10);
        if (!val[0] || ep == val || *ep != '\0' || b < 0 || b > 100) {
            set_err(err_buf, err_size, "brightness must be 0..100");
            return false;
        }
        display_set_brightness(target->display, (uint8_t)b);
        return true;
    }

    if (strcasecmp(action, "shape") == 0) {
        if (!target->layout) {
            set_err(err_buf, err_size, "shape unavailable in headless mode");
            return false;
        }
        char val[32] = {0};
        if (!query_param(query, qlen, "value", val, sizeof(val))) {
            copy_trunc(val, sizeof(val), path_arg);
        }
        MarkeePixelShape shape;
        if (!val[0] || !renderer_parse_pixel_shape(val, &shape)) {
            set_err(err_buf, err_size, "unknown pixel shape");
            return false;
        }
        target->layout->pixel_shape = shape;
        return true;
    }

    if (strcasecmp(action, "case") == 0) {
        if (!target->layout) {
            set_err(err_buf, err_size, "case unavailable in headless mode");
            return false;
        }
        char val[32] = {0};
        if (!query_param(query, qlen, "value", val, sizeof(val))) {
            copy_trunc(val, sizeof(val), path_arg);
        }
        MarkeeCaseTheme theme;
        if (!val[0] || !renderer_parse_case_theme(val, &theme)) {
            set_err(err_buf, err_size, "unknown case theme");
            return false;
        }
        target->layout->case_theme = theme;
        return true;
    }

    if (strcasecmp(action, "monochrome") == 0 || strcasecmp(action, "mono") == 0) {
        char val[32] = {0};
        if (!query_param(query, qlen, "value", val, sizeof(val)) &&
            !query_param(query, qlen, "color", val, sizeof(val))) {
            copy_trunc(val, sizeof(val), path_arg);
        }
        if (!val[0] || strcasecmp(val, "toggle") == 0) {
            bool en = false;
            uint8_t r = 0, g = 0, b = 0;
            display_get_monochrome(target->display, &en, &r, &g, &b);
            if (en) {
                display_set_monochrome(target->display, false, 0, 0, 0);
            } else {
                if (r == 0 && g == 0 && b == 0) {
                    r = target->mono_color ? target->mono_color->r : 255;
                    g = target->mono_color ? target->mono_color->g : 191;
                    b = target->mono_color ? target->mono_color->b : 0;
                }
                display_set_monochrome(target->display, true, r, g, b);
            }
            return true;
        }
        if (strcasecmp(val, "off") == 0 || strcasecmp(val, "false") == 0 || strcasecmp(val, "none") == 0) {
            display_set_monochrome(target->display, false, 0, 0, 0);
            return true;
        }
        if (strcasecmp(val, "on") == 0 || strcasecmp(val, "true") == 0) {
            uint8_t r = target->mono_color ? target->mono_color->r : 255;
            uint8_t g = target->mono_color ? target->mono_color->g : 191;
            uint8_t b = target->mono_color ? target->mono_color->b : 0;
            display_set_monochrome(target->display, true, r, g, b);
            return true;
        }
        MarkeeColor c;
        if (!draw_parse_color_string(val, &c)) {
            set_err(err_buf, err_size, "invalid monochrome color");
            return false;
        }
        if (target->mono_color) *target->mono_color = c;
        display_set_monochrome(target->display, true, c.r, c.g, c.b);
        return true;
    }

    if (strcasecmp(action, "alert") == 0) {
        char snd[256] = {0};
        if (!query_param(query, qlen, "melody", snd, sizeof(snd)) &&
            !query_param(query, qlen, "sound", snd, sizeof(snd))) {
            snprintf(snd, sizeof(snd), "%s", path_arg[0] ? path_arg : "ding");
        }
        uint8_t vol = 100;
        char vbuf[16] = {0};
        if (query_param(query, qlen, "volume", vbuf, sizeof(vbuf))) {
            char *ep = NULL;
            long v = strtol(vbuf, &ep, 10);
            if (ep == vbuf || *ep != '\0' || v < 0 || v > 100) {
                set_err(err_buf, err_size, "volume must be 0..100");
                return false;
            }
            vol = (uint8_t)v;
        }
        return trigger_sound_param(target->audio, snd, vol, err_buf, err_size);
    }

    if (strcasecmp(action, "clock") == 0) {
        char color[64] = "warmwhite", bg[64] = "black", font[32] = "6x8", fmt[16] = "24h";
        (void)query_param(query, qlen, "color", color, sizeof(color));
        (void)query_param(query, qlen, "bg", bg, sizeof(bg));
        (void)query_param(query, qlen, "font", font, sizeof(font));
        (void)query_param(query, qlen, "format", fmt, sizeof(fmt));
        char ec[128], eb[128], ef[64], efmt[32], json[512];
        json_escape(color, ec, sizeof(ec));
        json_escape(bg, eb, sizeof(eb));
        json_escape(font, ef, sizeof(ef));
        json_escape(fmt, efmt, sizeof(efmt));
        int n = snprintf(json, sizeof(json),
                         "[{\"op\":\"clear\",\"color\":\"%s\"},"
                         "{\"op\":\"clock\",\"color\":\"%s\",\"font\":\"%s\",\"format\":\"%s\"}]",
                         eb, ec, ef, efmt);
        if (n <= 0 || (size_t)n >= sizeof(json)) {
            set_err(err_buf, err_size, "clock payload too large");
            return false;
        }
        return draw_exec_json_ex(target->display, json, (size_t)n, 0.0, 0.0, NULL, err_buf, err_size);
    }

    if (strcasecmp(action, "timer") == 0) {
        char dur[64] = {0};
        if (!query_param(query, qlen, "duration", dur, sizeof(dur)) &&
            !query_param(query, qlen, "seconds", dur, sizeof(dur))) {
            copy_trunc(dur, sizeof(dur), path_arg);
        }
        double secs = 0.0;
        if (!dur[0] || !cli_parse_duration_sec(dur, &secs)) {
            set_err(err_buf, err_size, "timer requires duration (e.g. 5m, 90s)");
            return false;
        }
        char color[64] = "warmwhite", bg[64] = "black", font[32] = "6x8", sound[64] = {0}, bar_s[16] = {0};
        (void)query_param(query, qlen, "color", color, sizeof(color));
        (void)query_param(query, qlen, "bg", bg, sizeof(bg));
        (void)query_param(query, qlen, "font", font, sizeof(font));
        (void)query_param(query, qlen, "sound", sound, sizeof(sound));
        bool bar = true;
        if (query_param(query, qlen, "bar", bar_s, sizeof(bar_s))) {
            if (!parse_bool_param(bar_s, &bar)) {
                set_err(err_buf, err_size, "invalid bar parameter");
                return false;
            }
        }
        char ec[128], eb[128], ef[64], es[128], json[768];
        json_escape(color, ec, sizeof(ec));
        json_escape(bg, eb, sizeof(eb));
        json_escape(font, ef, sizeof(ef));
        int n;
        if (sound[0]) {
            json_escape(sound, es, sizeof(es));
            n = snprintf(json, sizeof(json),
                         "[{\"op\":\"clear\",\"color\":\"%s\"},"
                         "{\"op\":\"countdown\",\"seconds\":%.2f,\"color\":\"%s\",\"font\":\"%s\","
                         "\"bar\":%s,\"sound\":\"%s\"}]",
                         eb, secs, ec, ef, bar ? "true" : "false", es);
        } else {
            n = snprintf(json, sizeof(json),
                         "[{\"op\":\"clear\",\"color\":\"%s\"},"
                         "{\"op\":\"countdown\",\"seconds\":%.2f,\"color\":\"%s\",\"font\":\"%s\","
                         "\"bar\":%s}]",
                         eb, secs, ec, ef, bar ? "true" : "false");
        }
        if (n <= 0 || (size_t)n >= sizeof(json)) {
            set_err(err_buf, err_size, "timer payload too large");
            return false;
        }
        return draw_exec_json_ex(target->display, json, (size_t)n, 0.0, 0.0, NULL, err_buf, err_size);
    }

    if (strcasecmp(action, "say") == 0 || strcasecmp(action, "notify") == 0) {
        bool is_notify = strcasecmp(action, "notify") == 0;
        char text[512] = {0};
        if (!query_param(query, qlen, "text", text, sizeof(text))) {
            snprintf(text, sizeof(text), "%s", path_arg);
        }
        if (!text[0]) {
            set_err(err_buf, err_size, "missing text parameter");
            return false;
        }
        char color[64] = "warmwhite", bg[64] = "black", font[32] = "6x8";
        char label[64] = {0}, border[64] = {0}, sound[256] = {0};
        char scroll_s[16] = {0}, speed_s[32] = {0}, ttl_s[32] = {0};
        (void)query_param(query, qlen, "color", color, sizeof(color));
        (void)query_param(query, qlen, "bg", bg, sizeof(bg));
        (void)query_param(query, qlen, "font", font, sizeof(font));
        (void)query_param(query, qlen, "label", label, sizeof(label));
        (void)query_param(query, qlen, "border", border, sizeof(border));
        (void)query_param(query, qlen, "sound", sound, sizeof(sound));

        bool scroll = false;
        if (query_param(query, qlen, "scroll", scroll_s, sizeof(scroll_s))) {
            if (!parse_bool_param(scroll_s, &scroll)) {
                set_err(err_buf, err_size, "invalid scroll parameter");
                return false;
            }
        }
        char espeed[32] = "";
        if (query_param(query, qlen, "speed", speed_s, sizeof(speed_s))) {
            char *ep = NULL;
            double sp = strtod(speed_s, &ep);
            if (ep == speed_s || *ep != '\0' || !(sp > 0.0 && sp <= 1000.0)) {
                set_err(err_buf, err_size, "invalid speed parameter");
                return false;
            }
            snprintf(espeed, sizeof(espeed), ",\"speed\":%.2f", sp);
        }
        double ttl = is_notify ? 5.0 : 0.0;
        if (query_param(query, qlen, "ttl", ttl_s, sizeof(ttl_s))) {
            char *ep = NULL;
            double d = strtod(ttl_s, &ep);
            if (ep == ttl_s || *ep != '\0' || !(d > 0.0 && d <= 86400.0)) {
                set_err(err_buf, err_size, "ttl must be in (0, 86400]");
                return false;
            }
            ttl = d;
        }

        char et[1024], ec[128], eb[128], ef[64], ebdr[128] = {0};
        json_escape(text, et, sizeof(et));
        json_escape(color, ec, sizeof(ec));
        json_escape(bg, eb, sizeof(eb));
        json_escape(font, ef, sizeof(ef));

        char border_op[256] = "";
        if (border[0]) {
            json_escape(border, ebdr, sizeof(ebdr));
            snprintf(border_op, sizeof(border_op),
                     ",{\"op\":\"rect\",\"x\":0,\"y\":0,\"w\":%d,\"h\":%d,\"color\":\"%s\",\"fill\":false}",
                     target->display->width, target->display->height, ebdr);
        }

        char json[2048];
        int n;
        if (label[0]) {
            char elbl[128];
            json_escape(label, elbl, sizeof(elbl));
            n = snprintf(json, sizeof(json),
                         "[{\"op\":\"clear\",\"color\":\"%s\"}%s,"
                         "{\"op\":\"text\",\"y\":1,\"text\":\"%s\",\"color\":\"#8899aa\",\"font\":\"3x5\","
                         "\"align\":\"center\"},"
                         "{\"op\":\"text\",\"y\":8,\"text\":\"%s\",\"color\":\"%s\",\"font\":\"%s\","
                         "\"align\":\"center\",\"scroll\":%s%s}]",
                         eb, border_op, elbl, et, ec, ef, scroll ? "true" : "false", espeed);
        } else {
            n = snprintf(json, sizeof(json),
                         "[{\"op\":\"clear\",\"color\":\"%s\"}%s,"
                         "{\"op\":\"text\",\"y\":4,\"text\":\"%s\",\"color\":\"%s\",\"font\":\"%s\","
                         "\"align\":\"center\",\"scroll\":%s%s}]",
                         eb, border_op, et, ec, ef, scroll ? "true" : "false", espeed);
        }
        if (n <= 0 || (size_t)n >= sizeof(json)) {
            set_err(err_buf, err_size, "text payload too large");
            return false;
        }
        if (!draw_exec_json_ex(target->display, json, (size_t)n, ttl, 0.0, NULL, err_buf, err_size)) {
            return false;
        }
        if (sound[0]) {
            (void)trigger_sound_param(target->audio, sound, 100, NULL, 0);
        }
        return true;
    }

    if (strcasecmp(action, "draw") == 0) {
        size_t cap = qlen + 1;
        if (cap > 65536) cap = 65536;
        char *ops = malloc(cap);
        if (!ops) {
            set_err(err_buf, err_size, "out of memory");
            return false;
        }
        if (!query_param(query, qlen, "ops", ops, cap) || !ops[0]) {
            free(ops);
            set_err(err_buf, err_size, "draw requires ops parameter");
            return false;
        }
        double ttl = 0.0, clear_after = 0.0;
        char num[32] = {0};
        if (query_param(query, qlen, "ttl", num, sizeof(num))) {
            char *ep = NULL;
            double d = strtod(num, &ep);
            if (ep == num || *ep != '\0' || !(d > 0.0 && d <= 86400.0)) {
                free(ops);
                set_err(err_buf, err_size, "invalid ttl parameter");
                return false;
            }
            ttl = d;
        }
        if (query_param(query, qlen, "clear_after", num, sizeof(num))) {
            char *ep = NULL;
            double d = strtod(num, &ep);
            if (ep == num || *ep != '\0' || !(d > 0.0 && d <= 86400.0)) {
                free(ops);
                set_err(err_buf, err_size, "invalid clear_after parameter");
                return false;
            }
            clear_after = d;
        }
        bool ok = draw_exec_json_ex(target->display, ops, strlen(ops), ttl, clear_after,
                                    NULL, err_buf, err_size);
        free(ops);
        return ok;
    }

    set_err(err_buf, err_size, "unknown markee:// action");
    return false;
}
