#define _POSIX_C_SOURCE 200809L

#include "hooks.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <netdb.h>
#include <poll.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "draw.h"
#include "ini.h"
#include "ipc.h"
#include "json.h"
#include "keychain.h"
#include "mdns.h"

#define HOOK_HTTP_TIMEOUT_MS         2000
#define HOOK_MDNS_TIMEOUT_MS         800
#define HOOK_MDNS_CACHE_TTL_SEC      60.0
#define HOOK_DEFAULT_SCROLL_SPEED    26
#define HOOK_DEFAULT_MAX_CHARS       140
#define HOOK_DEFAULT_CLEAR_AFTER     30.0
#define HOOK_MAX_TRANSCRIPT_TAIL     65536
#define HOOK_MAX_STDIN_BYTES         (16 * 1024 * 1024)
#define HOOK_MAX_HTTP_RESP_BYTES     (256 * 1024)
#define HOOK_RECENT_FILES_MAX        24
#define HOOK_TEXT_BUF                512
#define HOOK_FILE_NAME_BUF           128

/* ============================================================================
 * Dynamic string buffer
 * ============================================================================ */

typedef struct {
    char *data;
    size_t len;
    size_t cap;
    bool oom;
} StrBuf;

static void sb_init(StrBuf *sb) {
    sb->data = NULL;
    sb->len = 0;
    sb->cap = 0;
    sb->oom = false;
}

static void sb_free(StrBuf *sb) {
    free(sb->data);
    sb->data = NULL;
    sb->len = 0;
    sb->cap = 0;
}

static bool sb_reserve(StrBuf *sb, size_t extra) {
    if (sb->oom) return false;
    if (extra > SIZE_MAX - sb->len - 1) {
        sb->oom = true;
        return false;
    }
    size_t need = sb->len + extra + 1;
    if (need <= sb->cap) return true;
    size_t ncap = sb->cap ? sb->cap : 128;
    while (ncap < need) {
        if (ncap > SIZE_MAX / 2) {
            ncap = need;
            break;
        }
        ncap *= 2;
    }
    char *nd = realloc(sb->data, ncap);
    if (!nd) {
        sb->oom = true;
        return false;
    }
    sb->data = nd;
    sb->cap = ncap;
    return true;
}

static void sb_append_n(StrBuf *sb, const char *s, size_t n) {
    if (n == 0) {
        if (sb_reserve(sb, 0)) sb->data[sb->len] = '\0';
        return;
    }
    if (!sb_reserve(sb, n)) return;
    memcpy(sb->data + sb->len, s, n);
    sb->len += n;
    sb->data[sb->len] = '\0';
}

static void sb_append(StrBuf *sb, const char *s) {
    if (!s) return;
    sb_append_n(sb, s, strlen(s));
}

static void sb_append_char(StrBuf *sb, char c) {
    sb_append_n(sb, &c, 1);
}

static void sb_appendf(StrBuf *sb, const char *fmt, ...) {
    if (sb->oom) return;
    va_list ap;
    va_start(ap, fmt);
    va_list ap2;
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0) {
        va_end(ap2);
        return;
    }
    if (!sb_reserve(sb, (size_t)n)) {
        va_end(ap2);
        return;
    }
    vsnprintf(sb->data + sb->len, (size_t)n + 1, fmt, ap2);
    va_end(ap2);
    sb->len += (size_t)n;
}

static void sb_append_json_str(StrBuf *sb, const char *s) {
    sb_append_char(sb, '"');
    if (s) {
        for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
            switch (*p) {
                case '"':  sb_append_n(sb, "\\\"", 2); break;
                case '\\': sb_append_n(sb, "\\\\", 2); break;
                case '\b': sb_append_n(sb, "\\b", 2); break;
                case '\f': sb_append_n(sb, "\\f", 2); break;
                case '\n': sb_append_n(sb, "\\n", 2); break;
                case '\r': sb_append_n(sb, "\\r", 2); break;
                case '\t': sb_append_n(sb, "\\t", 2); break;
                default:
                    if (*p < 0x20) {
                        sb_appendf(sb, "\\u%04x", (unsigned)*p);
                    } else {
                        sb_append_char(sb, (char)*p);
                    }
                    break;
            }
        }
    }
    sb_append_char(sb, '"');
}

/* ============================================================================
 * Small helpers
 * ============================================================================ */

static double wall_time_now(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) == 0) {
        return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
    }
    return (double)time(NULL);
}

static const char *get_tmp_dir(const char *override_dir) {
    if (override_dir && *override_dir) return override_dir;
    const char *env = getenv("TMPDIR");
    if (env && *env) return env;
    return "/tmp";
}

static bool contains_ci(const char *haystack, const char *needle) {
    if (!needle || !*needle) return true;
    if (!haystack) return false;
    size_t nlen = strlen(needle);
    for (const char *p = haystack; *p; p++) {
        size_t i = 0;
        while (i < nlen && p[i] &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            i++;
        }
        if (i == nlen) return true;
    }
    return false;
}

static bool str_in_list(const char *s, const char *const *list) {
    if (!s || !*s) return false;
    for (size_t i = 0; list[i] != NULL; i++) {
        if (strcmp(s, list[i]) == 0) return true;
    }
    return false;
}

static void extract_basename(const char *path, char *out, size_t out_size) {
    if (!out || out_size == 0) return;
    out[0] = '\0';
    if (!path || !*path) return;
    size_t len = strlen(path);
    while (len > 0 && (path[len - 1] == '/' || path[len - 1] == '\\')) {
        len--;
    }
    if (len == 0) return;
    size_t start = len;
    while (start > 0 && path[start - 1] != '/' && path[start - 1] != '\\') {
        start--;
    }
    size_t blen = len - start;
    if (blen >= out_size) blen = out_size - 1;
    memcpy(out, path + start, blen);
    out[blen] = '\0';
}

/* Decode one UTF-8 codepoint from [p, end). Always advances *pp by at least 1 byte. */
static uint32_t utf8_next(const unsigned char **pp, const unsigned char *end) {
    const unsigned char *p = *pp;
    unsigned char b0 = *p++;
    if (b0 < 0x80) {
        *pp = p;
        return b0;
    }
    if ((b0 & 0xE0) == 0xC0 && p < end && (p[0] & 0xC0) == 0x80) {
        uint32_t cp = ((uint32_t)(b0 & 0x1F) << 6) | (uint32_t)(p[0] & 0x3F);
        *pp = p + 1;
        return cp >= 0x80 ? cp : 0xFFFD;
    }
    if ((b0 & 0xF0) == 0xE0 && p + 1 < end &&
        (p[0] & 0xC0) == 0x80 && (p[1] & 0xC0) == 0x80) {
        uint32_t cp = ((uint32_t)(b0 & 0x0F) << 12) |
                      ((uint32_t)(p[0] & 0x3F) << 6) |
                      (uint32_t)(p[1] & 0x3F);
        *pp = p + 2;
        return cp >= 0x800 ? cp : 0xFFFD;
    }
    if ((b0 & 0xF8) == 0xF0 && p + 2 < end &&
        (p[0] & 0xC0) == 0x80 && (p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80) {
        uint32_t cp = ((uint32_t)(b0 & 0x07) << 18) |
                      ((uint32_t)(p[0] & 0x3F) << 12) |
                      ((uint32_t)(p[1] & 0x3F) << 6) |
                      (uint32_t)(p[2] & 0x3F);
        *pp = p + 3;
        return (cp >= 0x10000 && cp <= 0x10FFFF) ? cp : 0xFFFD;
    }
    *pp = p;
    return 0xFFFD;
}

static const char *transliterate_cp(uint32_t cp) {
    switch (cp) {
        case 0x2018:
        case 0x2019: return "'";
        case 0x201C:
        case 0x201D: return "\"";
        case 0x2013:
        case 0x2014:
        case 0x2022: return "-";
        case 0x2026: return "...";
        case 0x00A0: return " ";
        default:     return NULL;
    }
}

static bool is_allowed_3x5(char ch) {
    return (ch >= 'A' && ch <= 'Z') ||
           (ch >= '0' && ch <= '9') ||
           ch == ' ' || ch == '!' || ch == '.' || ch == ':' ||
           ch == '-' || ch == '+' || ch == '/';
}

/* ============================================================================
 * Public pure text & layout helpers
 * ============================================================================ */

void hook_elapsed_text(double seconds, bool upper, char *out, size_t out_size) {
    if (!out || out_size == 0) return;
    long s = seconds > 0.0 ? (long)seconds : 0;
    if (s < 60) {
        snprintf(out, out_size, "%ld%c", s, upper ? 'S' : 's');
    } else if (s < 3600) {
        snprintf(out, out_size, "%ld%c%02ld%c",
                 s / 60, upper ? 'M' : 'm',
                 s % 60, upper ? 'S' : 's');
    } else {
        snprintf(out, out_size, "%ld%c%02ld%c",
                 s / 3600, upper ? 'H' : 'h',
                 (s % 3600) / 60, upper ? 'M' : 'm');
    }
}

void hook_sanitize_3x5(const char *in, char *out, size_t out_size) {
    if (!out || out_size == 0) return;
    out[0] = '\0';
    if (!in || !*in) return;

    StrBuf sb;
    sb_init(&sb);
    const unsigned char *p = (const unsigned char *)in;
    const unsigned char *end = p + strlen(in);
    while (p < end) {
        uint32_t cp = utf8_next(&p, end);
        const char *rep = transliterate_cp(cp);
        if (rep) {
            for (const char *r = rep; *r; r++) {
                char ch = *r;
                if (ch == '_') ch = '-';
                else ch = (char)toupper((unsigned char)ch);
                sb_append_char(&sb, is_allowed_3x5(ch) ? ch : '-');
            }
        } else if (cp < 0x80) {
            char ch = (char)cp;
            if (ch == '_') ch = '-';
            else ch = (char)toupper((unsigned char)ch);
            sb_append_char(&sb, is_allowed_3x5(ch) ? ch : '-');
        } else {
            sb_append_char(&sb, '-');
        }
    }
    if (sb.data) {
        size_t s = 0;
        size_t e = sb.len;
        while (s < e && sb.data[s] == ' ') s++;
        while (e > s && sb.data[e - 1] == ' ') e--;
        size_t n = e - s;
        if (n >= out_size) n = out_size - 1;
        memcpy(out, sb.data + s, n);
        out[n] = '\0';
    }
    sb_free(&sb);
}

void hook_sanitize_ascii(const char *in, char *out, size_t out_size) {
    if (!out || out_size == 0) return;
    out[0] = '\0';
    if (!in || !*in) return;

    size_t o = 0;
    bool in_ws = true; /* suppress leading whitespace */
    const unsigned char *p = (const unsigned char *)in;
    const unsigned char *end = p + strlen(in);

    while (p < end && o + 1 < out_size) {
        uint32_t cp = utf8_next(&p, end);
        if (cp == 0x00A0 || (cp < 0x80 && isspace((unsigned char)cp))) {
            if (!in_ws) {
                out[o++] = ' ';
                in_ws = true;
            }
            continue;
        }
        in_ws = false;
        const char *rep = transliterate_cp(cp);
        if (rep) {
            for (const char *r = rep; *r && o + 1 < out_size; r++) {
                out[o++] = *r;
            }
        } else if (cp >= 0x20 && cp <= 0x7E) {
            out[o++] = (char)cp;
        } else {
            out[o++] = '?';
        }
    }
    while (o > 0 && out[o - 1] == ' ') o--;
    out[o] = '\0';
}

void hook_truncate_text(const char *in, int max_chars, char *out, size_t out_size) {
    if (!out || out_size == 0) return;
    out[0] = '\0';
    if (!in || !*in) return;

    char clean[HOOK_TEXT_BUF];
    hook_sanitize_ascii(in, clean, sizeof(clean));

    int limit = max_chars;
    if (limit < 16) limit = 16;
    if (limit > 400) limit = 400;

    size_t clen = strlen(clean);
    if (clen <= (size_t)limit) {
        snprintf(out, out_size, "%s", clean);
        return;
    }

    size_t cut = (size_t)(limit - 3);
    size_t last_sp = SIZE_MAX;
    for (size_t i = 0; i < cut; i++) {
        if (clean[i] == ' ') last_sp = i;
    }
    if (last_sp != SIZE_MAX && last_sp >= (size_t)(limit / 2)) {
        cut = last_sp;
    }
    while (cut > 0 && (clean[cut - 1] == ' ' || clean[cut - 1] == ',' ||
                       clean[cut - 1] == ';' || clean[cut - 1] == ':' ||
                       clean[cut - 1] == '-')) {
        cut--;
    }
    if (cut + 3 >= out_size) {
        cut = (out_size > 4) ? (out_size - 4) : 0;
    }
    memcpy(out, clean, cut);
    if (cut + 3 < out_size) {
        memcpy(out + cut, "...", 3);
        out[cut + 3] = '\0';
    } else {
        out[cut] = '\0';
    }
}

static bool is_xml_wrapper_tag(const char *s, size_t len, size_t pos, size_t *end_out) {
    /* Matches </?[A-Z][A-Z0-9_]*> */
    if (pos >= len || s[pos] != '<') return false;
    size_t i = pos + 1;
    if (i < len && s[i] == '/') i++;
    if (i >= len || !(s[i] >= 'A' && s[i] <= 'Z')) return false;
    i++;
    while (i < len && ((s[i] >= 'A' && s[i] <= 'Z') ||
                       (s[i] >= '0' && s[i] <= '9') ||
                       s[i] == '_')) {
        i++;
    }
    if (i < len && s[i] == '>') {
        *end_out = i + 1;
        return true;
    }
    return false;
}

static bool is_divider_line(const char *s, size_t len) {
    for (size_t i = 0; i < len; i++) {
        char c = s[i];
        if (c != '-' && c != '=' && c != '_' && c != '*' && c != '|' && c != ' ' && c != ':') {
            return false;
        }
    }
    return true;
}

static size_t strip_md_line_prefix(const char *s, size_t len) {
    if (len == 0) return 0;
    /* #{1,6}\s+ */
    if (s[0] == '#') {
        size_t h = 0;
        while (h < len && h < 6 && s[h] == '#') h++;
        if (h >= 1 && h < len && isspace((unsigned char)s[h])) {
            while (h < len && isspace((unsigned char)s[h])) h++;
            return h;
        }
        return 0;
    }
    /* [-*+>]\s+ */
    if ((s[0] == '-' || s[0] == '*' || s[0] == '+' || s[0] == '>') &&
        len >= 2 && isspace((unsigned char)s[1])) {
        size_t i = 1;
        while (i < len && isspace((unsigned char)s[i])) i++;
        return i;
    }
    /* \d+\.\s+ */
    if (isdigit((unsigned char)s[0])) {
        size_t i = 0;
        while (i < len && isdigit((unsigned char)s[i])) i++;
        if (i + 1 < len && s[i] == '.' && isspace((unsigned char)s[i + 1])) {
            i++;
            while (i < len && isspace((unsigned char)s[i])) i++;
            return i;
        }
    }
    return 0;
}

void hook_clean_prose(const char *in, int max_chars, bool last_paragraph, bool strip_xml,
                      char *out, size_t out_size) {
    if (!out || out_size == 0) return;
    out[0] = '\0';
    if (!in || !*in) return;

    const char *src = in;
    size_t slen = strlen(in);

    if (strip_xml) {
        const char *open = strstr(src, "<USER_REQUEST>");
        if (open) {
            const char *inner = open + 14;
            const char *close = strstr(inner, "</USER_REQUEST>");
            if (close) {
                while (inner < close && isspace((unsigned char)*inner)) inner++;
                while (close > inner && isspace((unsigned char)close[-1])) close--;
                src = inner;
                slen = (size_t)(close - inner);
            }
        }
    }

    /* Pass 1: strip ```...``` code blocks, optional XML wrapper tags, and [label](url) links */
    StrBuf stage;
    sb_init(&stage);
    size_t i = 0;
    while (i < slen) {
        if (i + 2 < slen && src[i] == '`' && src[i + 1] == '`' && src[i + 2] == '`') {
            /* Look for closing ``` */
            size_t close = SIZE_MAX;
            for (size_t j = i + 3; j + 2 < slen; j++) {
                if (src[j] == '`' && src[j + 1] == '`' && src[j + 2] == '`') {
                    close = j + 3;
                    break;
                }
            }
            if (close != SIZE_MAX) {
                sb_append_char(&stage, ' ');
                i = close;
                continue;
            }
        }
        if (strip_xml && src[i] == '<') {
            size_t tag_end = 0;
            if (is_xml_wrapper_tag(src, slen, i, &tag_end)) {
                sb_append_char(&stage, '\n');
                i = tag_end;
                continue;
            }
        }
        if (src[i] == '[') {
            /* Convert [label](url) -> label */
            size_t rb = i + 1;
            while (rb < slen && src[rb] != ']') rb++;
            if (rb > i + 1 && rb + 1 < slen && src[rb] == ']' && src[rb + 1] == '(') {
                size_t rp = rb + 2;
                while (rp < slen && src[rp] != ')') rp++;
                if (rp > rb + 2 && rp < slen && src[rp] == ')') {
                    sb_append_n(&stage, src + i + 1, rb - (i + 1));
                    i = rp + 1;
                    continue;
                }
            }
        }
        sb_append_char(&stage, src[i]);
        i++;
    }

    if (!stage.data || stage.oom) {
        sb_free(&stage);
        return;
    }

    /* Pass 2: split paragraphs on blank lines, clean markdown markers, pick first or last */
    StrBuf cur_para, chosen_para, line_buf;
    sb_init(&cur_para);
    sb_init(&chosen_para);
    sb_init(&line_buf);

    size_t pos = 0;
    bool have_first = false;
    while (pos <= stage.len) {
        size_t lstart = pos;
        while (pos < stage.len && stage.data[pos] != '\n') pos++;
        size_t lend = pos;
        if (pos < stage.len && stage.data[pos] == '\n') pos++;

        /* Trim whitespace on line */
        while (lstart < lend && isspace((unsigned char)stage.data[lstart])) lstart++;
        while (lend > lstart && isspace((unsigned char)stage.data[lend - 1])) lend--;

        bool is_blank = (lstart == lend);
        if (is_blank) {
            if (cur_para.len > 0) {
                if (!last_paragraph) {
                    if (!have_first) {
                        sb_append_n(&chosen_para, cur_para.data, cur_para.len);
                        have_first = true;
                        break;
                    }
                } else {
                    chosen_para.len = 0;
                    if (chosen_para.data) chosen_para.data[0] = '\0';
                    sb_append_n(&chosen_para, cur_para.data, cur_para.len);
                }
                cur_para.len = 0;
                if (cur_para.data) cur_para.data[0] = '\0';
            }
            if (pos >= stage.len) break;
            continue;
        }

        const char *lptr = stage.data + lstart;
        size_t llen = lend - lstart;
        if (!is_divider_line(lptr, llen)) {
            size_t skip = strip_md_line_prefix(lptr, llen);
            lptr += skip;
            llen -= skip;

            /* Strip **, __, and ` */
            line_buf.len = 0;
            if (line_buf.data) line_buf.data[0] = '\0';
            for (size_t k = 0; k < llen; ) {
                if (k + 1 < llen &&
                    ((lptr[k] == '*' && lptr[k + 1] == '*') ||
                     (lptr[k] == '_' && lptr[k + 1] == '_'))) {
                    k += 2;
                } else if (lptr[k] == '`') {
                    k += 1;
                } else {
                    sb_append_char(&line_buf, lptr[k]);
                    k++;
                }
            }
            if (line_buf.data && line_buf.len > 0) {
                char cleaned_line[HOOK_TEXT_BUF];
                hook_sanitize_ascii(line_buf.data, cleaned_line, sizeof(cleaned_line));
                if (cleaned_line[0]) {
                    if (cur_para.len > 0) sb_append_char(&cur_para, ' ');
                    sb_append(&cur_para, cleaned_line);
                }
            }
        }
        if (pos >= stage.len) break;
    }

    /* Flush final paragraph */
    if (cur_para.len > 0 && (!have_first || last_paragraph)) {
        chosen_para.len = 0;
        if (chosen_para.data) chosen_para.data[0] = '\0';
        sb_append_n(&chosen_para, cur_para.data, cur_para.len);
    }

    if (chosen_para.data && chosen_para.len > 0) {
        hook_truncate_text(chosen_para.data, max_chars, out, out_size);
    }

    sb_free(&line_buf);
    sb_free(&chosen_para);
    sb_free(&cur_para);
    sb_free(&stage);
}

void hook_wrap_two_lines(const char *text, int max_px,
                         char *line1, size_t line1_size,
                         char *line2, size_t line2_size) {
    if (line1 && line1_size > 0) line1[0] = '\0';
    if (line2 && line2_size > 0) line2[0] = '\0';
    if (!text || !*text) return;

    if (draw_measure_text(text, "prop") <= max_px) {
        if (line1 && line1_size > 0) snprintf(line1, line1_size, "%s", text);
        return;
    }

    /* Collect word spans (splitting on ASCII whitespace, matching Python str.split()) */
    const char *p = text;
    StrBuf l1, cand, l2;
    sb_init(&l1);
    sb_init(&cand);
    sb_init(&l2);

    bool wrapped = false;
    while (*p) {
        while (*p && isspace((unsigned char)*p)) p++;
        if (!*p) break;
        const char *wstart = p;
        while (*p && !isspace((unsigned char)*p)) p++;
        size_t wlen = (size_t)(p - wstart);

        if (!wrapped) {
            cand.len = 0;
            if (cand.data) cand.data[0] = '\0';
            if (l1.len > 0) {
                sb_append_n(&cand, l1.data, l1.len);
                sb_append_char(&cand, ' ');
            }
            sb_append_n(&cand, wstart, wlen);
            if (l1.len > 0 && cand.data && draw_measure_text(cand.data, "prop") > max_px) {
                wrapped = true;
                sb_append_n(&l2, wstart, wlen);
            } else {
                if (l1.len > 0) sb_append_char(&l1, ' ');
                sb_append_n(&l1, wstart, wlen);
            }
        } else {
            if (l2.len > 0) sb_append_char(&l2, ' ');
            sb_append_n(&l2, wstart, wlen);
        }
    }

    if (!wrapped) {
        if (line1 && line1_size > 0) snprintf(line1, line1_size, "%s", text);
    } else {
        if (line1 && line1_size > 0 && l1.data) snprintf(line1, line1_size, "%s", l1.data);
        if (line2 && line2_size > 0 && l2.data) snprintf(line2, line2_size, "%s", l2.data);
    }

    sb_free(&l2);
    sb_free(&cand);
    sb_free(&l1);
}

static void rstrip_dash_space(char *s) {
    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == '-' || s[len - 1] == ' ')) {
        s[--len] = '\0';
    }
}

void hook_build_header(const char *project, const char *label, const char *counts_tag,
                       int clip_w, char *out, size_t out_size) {
    if (!out || out_size == 0) return;
    out[0] = '\0';

    char proj[128], lbl[128], tag[128];
    hook_sanitize_3x5(project ? project : "", proj, sizeof(proj));
    hook_sanitize_3x5(label ? label : "", lbl, sizeof(lbl));
    hook_sanitize_3x5(counts_tag ? counts_tag : "", tag, sizeof(tag));

    int max_chars = clip_w / 4;
    if (max_chars < 1) max_chars = 1;

    char base[260];
    if (lbl[0] && proj[0]) {
        snprintf(base, sizeof(base), "%s:%s", lbl, proj);
    } else if (lbl[0]) {
        snprintf(base, sizeof(base), "%s", lbl);
    } else {
        snprintf(base, sizeof(base), "%s", proj);
    }

    if (tag[0] && base[0]) {
        char combined[400];
        snprintf(combined, sizeof(combined), "%s %s", base, tag);
        if ((int)strlen(combined) <= max_chars) {
            snprintf(out, out_size, "%s", combined);
            return;
        }
        if (lbl[0] && proj[0]) {
            int prefix_len = (int)strlen(lbl) + 1; /* "LBL:" */
            int avail = max_chars - prefix_len - (int)strlen(tag) - 1;
            if (avail >= 3) {
                char cut[128];
                snprintf(cut, sizeof(cut), "%.*s", avail, proj);
                rstrip_dash_space(cut);
                snprintf(out, out_size, "%s:%s %s", lbl, cut, tag);
                return;
            }
            if ((int)strlen(base) <= max_chars) {
                snprintf(out, out_size, "%s", base);
                return;
            }
            int avail_no_tag = max_chars - prefix_len;
            if (avail_no_tag >= 3) {
                char cut[128];
                snprintf(cut, sizeof(cut), "%.*s", avail_no_tag, proj);
                rstrip_dash_space(cut);
                snprintf(out, out_size, "%s:%s", lbl, cut);
                return;
            }
            snprintf(out, out_size, "%s", lbl);
            return;
        }
        int avail = max_chars - (int)strlen(tag) - 1;
        if (avail >= 4) {
            char cut[260];
            snprintf(cut, sizeof(cut), "%.*s", avail, base);
            rstrip_dash_space(cut);
            snprintf(out, out_size, "%s %s", cut, tag);
            return;
        }
    }
    snprintf(out, out_size, "%s", base[0] ? base : tag);
}

typedef struct {
    int x;
    int y;
    int clip_w;
    int clip_h;
    char text[HOOK_TEXT_BUF];
    const char *color;
    bool overflows;
} HookTextOp;

static void append_text_op_json(StrBuf *sb, const HookTextOp *op, bool with_scroll, int scroll_speed) {
    sb_appendf(sb, ",{\"op\":\"text\",\"x\":%d,\"y\":%d,\"text\":", op->x, op->y);
    sb_append_json_str(sb, op->text);
    sb_append(sb, ",\"font\":\"prop\",\"color\":");
    sb_append_json_str(sb, op->color);
    sb_appendf(sb, ",\"clip\":[%d,%d,%d,%d]", op->x, op->y, op->clip_w, op->clip_h);
    if (with_scroll) {
        int sp = scroll_speed;
        if (sp < 5) sp = 5;
        if (sp > 120) sp = 120;
        sb_appendf(sb, ",\"scroll\":1,\"speed\":%d", sp);
    }
    sb_append_char(sb, '}');
}

bool hook_build_screen_json(const char *project, const char *label, const char *counts_tag,
                            const char *icon, const char *color,
                            const char *primary, const char *detail,
                            int width, int height, int small_h, int prop_h,
                            int scroll_speed, int max_chars,
                            char **out_json, size_t *out_len) {
    if (!out_json || !out_len) return false;
    *out_json = NULL;
    *out_len = 0;

    if (width <= 0) width = 72;
    if (height <= 0) height = 16;
    if (small_h <= 0) small_h = 5;
    if (prop_h <= 0) prop_h = 9;

    int clip_x = 12;
    int clip_w = width - clip_x - 1;
    if (clip_w < 8) clip_w = 8;

    int hdr_y = 1;
    int line2_y = hdr_y + small_h + 1;
    int line3_y = line2_y + prop_h + 1;
    int band2_h = line2_y + prop_h;
    int band3_h = line3_y + prop_h;
    bool three_line = (height >= band3_h);
    int band_h = three_line ? band3_h : band2_h;
    int icon_y = (band_h - 8) / 2;
    if (icon_y < 0) icon_y = 0;
    int top = (height - band_h) / 2;
    if (top < 0) top = 0;

    StrBuf sb;
    sb_init(&sb);
    sb_append(&sb, "[{\"op\":\"clear\"},{\"op\":\"icon\",\"name\":");
    sb_append_json_str(&sb, icon ? icon : "bolt");
    sb_appendf(&sb, ",\"x\":2,\"y\":%d,\"color\":", icon_y + top);
    sb_append_json_str(&sb, color ? color : "#ffb000");
    sb_append_char(&sb, '}');

    char hdr[260];
    hook_build_header(project, label, counts_tag, clip_w, hdr, sizeof(hdr));
    if (hdr[0]) {
        sb_appendf(&sb, ",{\"op\":\"text\",\"x\":%d,\"y\":%d,\"text\":", clip_x, hdr_y + top);
        sb_append_json_str(&sb, hdr);
        sb_appendf(&sb, ",\"font\":\"3x5\",\"color\":\"#8899aa\",\"clip\":[%d,%d,%d,%d]}",
                   clip_x, hdr_y + top, clip_w, small_h);
    }

    char msg[HOOK_TEXT_BUF];
    char extra[HOOK_TEXT_BUF];
    hook_truncate_text(primary ? primary : "", max_chars, msg, sizeof(msg));
    if (detail && *detail) {
        hook_truncate_text(detail, max_chars, extra, sizeof(extra));
    } else {
        extra[0] = '\0';
    }

    HookTextOp ops[2];
    int op_count = 0;

    if (three_line) {
        char l2[HOOK_TEXT_BUF], l3[HOOK_TEXT_BUF];
        const char *l3_color = color ? color : "#ffb000";
        if (extra[0]) {
            snprintf(l2, sizeof(l2), "%s", msg);
            snprintf(l3, sizeof(l3), "%s", extra);
            l3_color = "#d8e2ec";
        } else {
            hook_wrap_two_lines(msg, clip_w, l2, sizeof(l2), l3, sizeof(l3));
        }

        ops[op_count].x = clip_x;
        ops[op_count].y = line2_y + top;
        ops[op_count].clip_w = clip_w;
        ops[op_count].clip_h = prop_h;
        snprintf(ops[op_count].text, sizeof(ops[op_count].text), "%s", l2);
        ops[op_count].color = color ? color : "#ffb000";
        ops[op_count].overflows = draw_measure_text(l2, "prop") > clip_w;
        op_count++;

        if (l3[0]) {
            ops[op_count].x = clip_x;
            ops[op_count].y = line3_y + top;
            ops[op_count].clip_w = clip_w;
            ops[op_count].clip_h = prop_h;
            snprintf(ops[op_count].text, sizeof(ops[op_count].text), "%s", l3);
            ops[op_count].color = l3_color;
            ops[op_count].overflows = draw_measure_text(l3, "prop") > clip_w;
            op_count++;
        }
    } else {
        ops[op_count].x = clip_x;
        ops[op_count].y = line2_y + top;
        ops[op_count].clip_w = clip_w;
        ops[op_count].clip_h = prop_h;
        snprintf(ops[op_count].text, sizeof(ops[op_count].text), "%s", msg);
        ops[op_count].color = color ? color : "#ffb000";
        ops[op_count].overflows = draw_measure_text(msg, "prop") > clip_w;
        op_count++;
    }

    int scroll_idx = -1;
    for (int i = 0; i < op_count; i++) {
        if (ops[i].overflows) scroll_idx = i;
    }
    for (int i = 0; i < op_count; i++) {
        if (i != scroll_idx) {
            append_text_op_json(&sb, &ops[i], false, scroll_speed);
        }
    }
    if (scroll_idx >= 0) {
        append_text_op_json(&sb, &ops[scroll_idx], true, scroll_speed);
    }

    sb_append_char(&sb, ']');
    if (sb.oom || !sb.data) {
        sb_free(&sb);
        return false;
    }
    *out_json = sb.data;
    *out_len = sb.len;
    return true;
}

/* ============================================================================
 * Per-session state persistence (shared between Claude & Antigravity)
 * ============================================================================ */

typedef struct {
    double turn_start;
    double last_think_start;
    int64_t transcript_offset;
    int last_user_step;
    char last_user_input[HOOK_TEXT_BUF];
    int reads;
    char read_files[HOOK_RECENT_FILES_MAX][HOOK_FILE_NAME_BUF];
    int read_files_count;
    int edits;
    char edit_files[HOOK_RECENT_FILES_MAX][HOOK_FILE_NAME_BUF];
    int edit_files_count;
    int cmds;
    char last_cmd[HOOK_TEXT_BUF];
    char last_action[HOOK_TEXT_BUF];
    char last_thought[HOOK_TEXT_BUF];
    int last_thought_seq;
    int shown_thought_seq;
    char last_note[HOOK_TEXT_BUF];
    int last_note_seq;
    int shown_note_seq;
    int seq;
    char current_step[HOOK_TEXT_BUF];
} HookState;

static void state_init_empty(HookState *st, MarkeeHookKind kind) {
    memset(st, 0, sizeof(*st));
    if (kind == MARKEE_HOOK_ANTIGRAVITY) {
        st->last_user_step = -1;
        st->last_thought_seq = -1;
        st->shown_thought_seq = -1;
        st->last_note_seq = -1;
        st->shown_note_seq = -1;
    }
}

static void state_reset_turn(HookState *st, MarkeeHookKind kind, double now) {
    st->turn_start = now;
    st->last_think_start = 0.0;
    st->reads = 0;
    st->read_files_count = 0;
    st->edits = 0;
    st->edit_files_count = 0;
    st->cmds = 0;
    st->last_cmd[0] = '\0';
    st->last_action[0] = '\0';
    st->last_thought[0] = '\0';
    st->last_note[0] = '\0';
    st->current_step[0] = '\0';
    if (kind == MARKEE_HOOK_ANTIGRAVITY) {
        st->last_thought_seq = -1;
        st->shown_thought_seq = -1;
        st->last_note_seq = -1;
        st->shown_note_seq = -1;
    } else {
        st->last_thought_seq = 0;
        st->last_note_seq = 0;
    }
}

static void state_file_path(MarkeeHookKind kind, const char *session_id,
                            const char *state_dir, char *out, size_t out_size) {
    char safe[65];
    size_t o = 0;
    if (session_id) {
        for (const char *p = session_id; *p && o < 64; p++) {
            unsigned char c = (unsigned char)*p;
            if (isalnum(c) || c == '_' || c == '-') {
                safe[o++] = (char)c;
            }
        }
    }
    if (o == 0) {
        memcpy(safe, "default", 8);
    } else {
        safe[o] = '\0';
    }
    const char *prefix = (kind == MARKEE_HOOK_CLAUDE) ? "markee-claude" : "markee-antigravity";
    snprintf(out, out_size, "%s/%s-%s.json", get_tmp_dir(state_dir), prefix, safe);
}

static void push_recent_file(char items[HOOK_RECENT_FILES_MAX][HOOK_FILE_NAME_BUF],
                             int *count, const char *item) {
    if (!item || !*item) return;
    int existing = -1;
    for (int i = 0; i < *count; i++) {
        if (strcmp(items[i], item) == 0) {
            existing = i;
            break;
        }
    }
    if (existing == 0) return;
    int shift_from = (existing > 0) ? existing : (*count < HOOK_RECENT_FILES_MAX ? *count : HOOK_RECENT_FILES_MAX - 1);
    if (existing < 0 && *count < HOOK_RECENT_FILES_MAX) {
        (*count)++;
    }
    for (int i = shift_from; i > 0; i--) {
        memcpy(items[i], items[i - 1], HOOK_FILE_NAME_BUF);
    }
    snprintf(items[0], HOOK_FILE_NAME_BUF, "%s", item);
}

static void format_file_list(char items[HOOK_RECENT_FILES_MAX][HOOK_FILE_NAME_BUF],
                             int count, char *out, size_t out_size) {
    if (!out || out_size == 0) return;
    out[0] = '\0';
    if (count <= 0) return;
    if (count == 1) {
        snprintf(out, out_size, "%s", items[0]);
    } else if (count == 2) {
        snprintf(out, out_size, "%s, %s", items[0], items[1]);
    } else {
        snprintf(out, out_size, "%s, %s, +%d", items[0], items[1], count - 2);
    }
}

static void format_counts_header(const HookState *st, char *out, size_t out_size) {
    if (!out || out_size == 0) return;
    out[0] = '\0';
    size_t pos = 0;
    if (st->reads > 0) {
        pos += (size_t)snprintf(out + pos, out_size - pos, "%s%dR", pos ? " " : "", st->reads);
    }
    if (st->edits > 0 && pos < out_size) {
        pos += (size_t)snprintf(out + pos, out_size - pos, "%s%dE", pos ? " " : "", st->edits);
    }
    if (st->cmds > 0 && pos < out_size) {
        snprintf(out + pos, out_size - pos, "%s%dC", pos ? " " : "", st->cmds);
    }
}

static void format_turn_summary(const HookState *st, char *out, size_t out_size) {
    if (!out || out_size == 0) return;
    out[0] = '\0';
    size_t pos = 0;
    if (st->reads > 0) {
        pos += (size_t)snprintf(out + pos, out_size - pos, "%s%d read", pos ? ", " : "", st->reads);
    }
    if (st->edits > 0 && pos < out_size) {
        pos += (size_t)snprintf(out + pos, out_size - pos, "%s%d edit", pos ? ", " : "", st->edits);
    }
    if (st->cmds > 0 && pos < out_size) {
        snprintf(out + pos, out_size - pos, "%s%d cmd", pos ? ", " : "", st->cmds);
    }
}

static const char *best_detail(const HookState *st) {
    if (st->last_note[0] && st->last_note_seq >= st->last_thought_seq) {
        return st->last_note;
    }
    if (st->last_thought[0]) return st->last_thought;
    if (st->last_note[0]) return st->last_note;
    if (st->current_step[0]) return st->current_step;
    return st->last_user_input;
}

static void copy_json_str_field(const JsonValue *obj, const char *key, char *dst, size_t dst_size) {
    const char *s = json_as_string(json_obj_get(obj, key));
    if (s) snprintf(dst, dst_size, "%s", s);
}

static void copy_json_str_array(const JsonValue *obj, const char *key,
                                char dst[HOOK_RECENT_FILES_MAX][HOOK_FILE_NAME_BUF], int *count) {
    *count = 0;
    const JsonValue *arr = json_obj_get(obj, key);
    if (!arr || arr->type != JSON_ARRAY) return;
    for (size_t i = 0; i < arr->u.arr.count && *count < HOOK_RECENT_FILES_MAX; i++) {
        const char *s = json_as_string(arr->u.arr.items[i]);
        if (s && *s) {
            snprintf(dst[*count], HOOK_FILE_NAME_BUF, "%s", s);
            (*count)++;
        }
    }
}

static char *read_file_all(const char *path, size_t max_bytes, size_t *out_len) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return NULL;
    size_t cap = 4096, len = 0;
    char *buf = malloc(cap);
    if (!buf) {
        fclose(fp);
        return NULL;
    }
    for (;;) {
        if (len + 1 >= cap) {
            if (cap >= max_bytes) break;
            size_t ncap = cap * 2;
            if (ncap > max_bytes) ncap = max_bytes;
            char *nb = realloc(buf, ncap);
            if (!nb) {
                free(buf);
                fclose(fp);
                return NULL;
            }
            buf = nb;
            cap = ncap;
        }
        size_t n = fread(buf + len, 1, cap - len - 1, fp);
        len += n;
        if (n == 0) break;
    }
    fclose(fp);
    buf[len] = '\0';
    if (out_len) *out_len = len;
    return buf;
}

static bool write_file_atomic(const char *path, const char *data, size_t len) {
    char tmp[1088];
    int n = snprintf(tmp, sizeof(tmp), "%s.%ld.tmp", path, (long)getpid());
    if (n <= 0 || (size_t)n >= sizeof(tmp)) return false;
    FILE *fp = fopen(tmp, "wb");
    if (!fp) return false;
    bool ok = (fwrite(data, 1, len, fp) == len);
    if (fclose(fp) != 0) ok = false;
    if (ok) {
        if (rename(tmp, path) != 0) ok = false;
    }
    if (!ok) unlink(tmp);
    return ok;
}

static void state_load(const char *path, MarkeeHookKind kind, HookState *st) {
    state_init_empty(st, kind);
    size_t len = 0;
    char *raw = read_file_all(path, 256 * 1024, &len);
    if (!raw) return;

    JsonValue *root = json_parse(raw, len, NULL, 0);
    free(raw);
    if (!root || root->type != JSON_OBJECT) {
        json_free(root);
        return;
    }

    double dv = 0.0;
    int iv = 0;
    if (json_as_double(json_obj_get(root, "turn_start"), &dv)) st->turn_start = dv;
    if (json_as_double(json_obj_get(root, "last_think_start"), &dv)) st->last_think_start = dv;
    if (json_as_double(json_obj_get(root, "transcript_offset"), &dv) && dv >= 0.0) {
        st->transcript_offset = (int64_t)llround(dv);
    }
    if (json_as_int(json_obj_get(root, "last_user_step"), &iv)) st->last_user_step = iv;
    copy_json_str_field(root, "last_user_input", st->last_user_input, sizeof(st->last_user_input));
    if (json_as_int(json_obj_get(root, "reads"), &iv)) st->reads = iv;
    copy_json_str_array(root, "read_files", st->read_files, &st->read_files_count);
    if (json_as_int(json_obj_get(root, "edits"), &iv)) st->edits = iv;
    copy_json_str_array(root, "edit_files", st->edit_files, &st->edit_files_count);
    if (json_as_int(json_obj_get(root, "cmds"), &iv)) st->cmds = iv;
    copy_json_str_field(root, "last_cmd", st->last_cmd, sizeof(st->last_cmd));
    copy_json_str_field(root, "last_action", st->last_action, sizeof(st->last_action));
    copy_json_str_field(root, "last_thought", st->last_thought, sizeof(st->last_thought));
    copy_json_str_field(root, "last_note", st->last_note, sizeof(st->last_note));
    copy_json_str_field(root, "current_step", st->current_step, sizeof(st->current_step));

    if (kind == MARKEE_HOOK_ANTIGRAVITY) {
        if (json_as_int(json_obj_get(root, "last_thought_step"), &iv)) st->last_thought_seq = iv;
        if (json_as_int(json_obj_get(root, "shown_thought_step"), &iv)) st->shown_thought_seq = iv;
        if (json_as_int(json_obj_get(root, "last_note_step"), &iv)) st->last_note_seq = iv;
        if (json_as_int(json_obj_get(root, "shown_note_step"), &iv)) st->shown_note_seq = iv;
    } else {
        if (json_as_int(json_obj_get(root, "last_thought_seq"), &iv)) st->last_thought_seq = iv;
        if (json_as_int(json_obj_get(root, "last_note_seq"), &iv)) st->last_note_seq = iv;
        if (json_as_int(json_obj_get(root, "seq"), &iv)) st->seq = iv;
    }

    json_free(root);
}

static void append_str_array_json(StrBuf *sb, const char *key,
                                  char items[HOOK_RECENT_FILES_MAX][HOOK_FILE_NAME_BUF], int count) {
    sb_appendf(sb, ",\"%s\":[", key);
    for (int i = 0; i < count; i++) {
        if (i > 0) sb_append_char(sb, ',');
        sb_append_json_str(sb, items[i]);
    }
    sb_append_char(sb, ']');
}

static void state_save(const char *path, MarkeeHookKind kind, const HookState *st) {
    StrBuf sb;
    sb_init(&sb);
    sb_appendf(&sb, "{\"turn_start\":%.6f,\"transcript_offset\":%lld",
               st->turn_start, (long long)st->transcript_offset);
    if (kind == MARKEE_HOOK_ANTIGRAVITY) {
        sb_appendf(&sb, ",\"last_think_start\":%.6f,\"last_user_step\":%d",
                   st->last_think_start, st->last_user_step);
    }
    sb_append(&sb, ",\"last_user_input\":");
    sb_append_json_str(&sb, st->last_user_input);
    sb_appendf(&sb, ",\"reads\":%d", st->reads);
    append_str_array_json(&sb, "read_files", (char (*)[HOOK_FILE_NAME_BUF])st->read_files, st->read_files_count);
    sb_appendf(&sb, ",\"edits\":%d", st->edits);
    append_str_array_json(&sb, "edit_files", (char (*)[HOOK_FILE_NAME_BUF])st->edit_files, st->edit_files_count);
    sb_appendf(&sb, ",\"cmds\":%d,\"last_cmd\":", st->cmds);
    sb_append_json_str(&sb, st->last_cmd);
    sb_append(&sb, ",\"last_action\":");
    sb_append_json_str(&sb, st->last_action);
    sb_append(&sb, ",\"last_thought\":");
    sb_append_json_str(&sb, st->last_thought);
    sb_append(&sb, ",\"last_note\":");
    sb_append_json_str(&sb, st->last_note);
    sb_append(&sb, ",\"current_step\":");
    sb_append_json_str(&sb, st->current_step);

    if (kind == MARKEE_HOOK_ANTIGRAVITY) {
        sb_appendf(&sb, ",\"last_thought_step\":%d,\"shown_thought_step\":%d,"
                        "\"last_note_step\":%d,\"shown_note_step\":%d}",
                   st->last_thought_seq, st->shown_thought_seq,
                   st->last_note_seq, st->shown_note_seq);
    } else {
        sb_appendf(&sb, ",\"last_thought_seq\":%d,\"last_note_seq\":%d,\"seq\":%d}",
                   st->last_thought_seq, st->last_note_seq, st->seq);
    }

    if (sb.data && !sb.oom) {
        write_file_atomic(path, sb.data, sb.len);
    }
    sb_free(&sb);
}

/* ============================================================================
 * Incremental JSONL transcript tailer (shared I/O + per-agent parser)
 * ============================================================================ */

typedef void (*TranscriptLineFn)(const JsonValue *entry, void *ctx);

static void tail_jsonl_file(const char *path, int64_t *offset_io,
                            TranscriptLineFn fn, void *ctx) {
    if (!path || !*path || !offset_io) return;

    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) return;
    int64_t size = (int64_t)st.st_size;

    int64_t offset = *offset_io;
    if (offset < 0 || offset > size) offset = 0;

    bool skip_partial = false;
    if (offset == 0 && size > HOOK_MAX_TRANSCRIPT_TAIL) {
        offset = size - HOOK_MAX_TRANSCRIPT_TAIL;
        skip_partial = true;
    }
    if (offset == size) return;

    int64_t to_read = size - offset;
    /* Cap single read to 4 MiB so an enormous transcript burst can't blow memory */
    if (to_read > 4 * 1024 * 1024) {
        offset = size - (4 * 1024 * 1024);
        to_read = 4 * 1024 * 1024;
        skip_partial = true;
    }

    FILE *fp = fopen(path, "rb");
    if (!fp) return;
    if (fseeko(fp, (off_t)offset, SEEK_SET) != 0) {
        fclose(fp);
        return;
    }

    char *chunk = malloc((size_t)to_read + 1);
    if (!chunk) {
        fclose(fp);
        return;
    }
    size_t got = fread(chunk, 1, (size_t)to_read, fp);
    fclose(fp);
    chunk[got] = '\0';

    /* Only consume up to the last newline so partial writes wait for next event */
    size_t last_nl = SIZE_MAX;
    for (size_t i = got; i > 0; i--) {
        if (chunk[i - 1] == '\n') {
            last_nl = i - 1;
            break;
        }
    }
    if (last_nl == SIZE_MAX) {
        free(chunk);
        return;
    }

    *offset_io = offset + (int64_t)(last_nl + 1);

    size_t pos = 0;
    bool first_line = true;
    while (pos <= last_nl) {
        size_t lstart = pos;
        while (pos <= last_nl && chunk[pos] != '\n') pos++;
        size_t lend = pos;
        pos++; /* skip '\n' */

        if (first_line && skip_partial) {
            first_line = false;
            continue;
        }
        first_line = false;

        while (lstart < lend && isspace((unsigned char)chunk[lstart])) lstart++;
        while (lend > lstart && isspace((unsigned char)chunk[lend - 1])) lend--;
        if (lstart >= lend) continue;

        JsonValue *entry = json_parse(chunk + lstart, lend - lstart, NULL, 0);
        if (entry) {
            if (entry->type == JSON_OBJECT) {
                fn(entry, ctx);
            }
            json_free(entry);
        }
    }

    free(chunk);
}

typedef struct {
    HookState *state;
    int max_chars;
    bool saw_new_user_turn;
} TranscriptCtx;

static void claude_transcript_entry(const JsonValue *entry, void *vctx) {
    TranscriptCtx *ctx = (TranscriptCtx *)vctx;
    HookState *st = ctx->state;

    const JsonValue *msg = json_obj_get(entry, "message");
    if (!msg || msg->type != JSON_OBJECT) return;

    const char *role = json_as_string(json_obj_get(msg, "role"));
    if (!role || !*role) role = json_as_string(json_obj_get(entry, "type"));
    if (!role || strcmp(role, "assistant") != 0) return;

    const JsonValue *content = json_obj_get(msg, "content");
    if (!content) return;

    if (content->type == JSON_STRING) {
        char cleaned[HOOK_TEXT_BUF];
        hook_clean_prose(content->u.sval, ctx->max_chars, false, false, cleaned, sizeof(cleaned));
        if (cleaned[0]) {
            st->seq++;
            snprintf(st->last_note, sizeof(st->last_note), "%s", cleaned);
            st->last_note_seq = st->seq;
        }
    } else if (content->type == JSON_ARRAY) {
        for (size_t i = 0; i < content->u.arr.count; i++) {
            const JsonValue *block = content->u.arr.items[i];
            if (!block || block->type != JSON_OBJECT) continue;
            const char *btype = json_as_string(json_obj_get(block, "type"));
            if (!btype) continue;
            if (strcmp(btype, "thinking") == 0) {
                const char *th = json_as_string(json_obj_get(block, "thinking"));
                if (th && *th) {
                    char cleaned[HOOK_TEXT_BUF];
                    hook_clean_prose(th, ctx->max_chars, true, false, cleaned, sizeof(cleaned));
                    if (cleaned[0]) {
                        st->seq++;
                        snprintf(st->last_thought, sizeof(st->last_thought), "%s", cleaned);
                        st->last_thought_seq = st->seq;
                    }
                }
            } else if (strcmp(btype, "text") == 0) {
                const char *tx = json_as_string(json_obj_get(block, "text"));
                if (tx && *tx) {
                    char cleaned[HOOK_TEXT_BUF];
                    hook_clean_prose(tx, ctx->max_chars, false, false, cleaned, sizeof(cleaned));
                    if (cleaned[0]) {
                        st->seq++;
                        snprintf(st->last_note, sizeof(st->last_note), "%s", cleaned);
                        st->last_note_seq = st->seq;
                    }
                }
            }
        }
    }
}

static void antigravity_transcript_entry(const JsonValue *entry, void *vctx) {
    TranscriptCtx *ctx = (TranscriptCtx *)vctx;
    HookState *st = ctx->state;

    int step_idx = -1;
    (void)json_as_int(json_obj_get(entry, "step_index"), &step_idx);
    const char *etype = json_as_string(json_obj_get(entry, "type"));
    if (!etype) return;

    if (strcmp(etype, "USER_INPUT") == 0 && step_idx > st->last_user_step) {
        st->last_user_step = step_idx;
        ctx->saw_new_user_turn = true;
        st->last_thought[0] = '\0';
        st->last_thought_seq = -1;
        st->last_note[0] = '\0';
        st->last_note_seq = -1;
        const char *content = json_as_string(json_obj_get(entry, "content"));
        if (content && *content) {
            char snippet[HOOK_TEXT_BUF];
            hook_clean_prose(content, ctx->max_chars, false, true, snippet, sizeof(snippet));
            if (snippet[0]) {
                snprintf(st->last_user_input, sizeof(st->last_user_input), "%s", snippet);
            }
        }
    } else if (strcmp(etype, "PLANNER_RESPONSE") == 0) {
        const char *thinking = json_as_string(json_obj_get(entry, "thinking"));
        if (thinking && *thinking) {
            char cleaned[HOOK_TEXT_BUF];
            hook_clean_prose(thinking, ctx->max_chars, true, true, cleaned, sizeof(cleaned));
            if (cleaned[0]) {
                snprintf(st->last_thought, sizeof(st->last_thought), "%s", cleaned);
                st->last_thought_seq = step_idx;
            }
        }
        const char *content = json_as_string(json_obj_get(entry, "content"));
        if (content && *content) {
            char cleaned[HOOK_TEXT_BUF];
            hook_clean_prose(content, ctx->max_chars, false, true, cleaned, sizeof(cleaned));
            if (cleaned[0]) {
                snprintf(st->last_note, sizeof(st->last_note), "%s", cleaned);
                st->last_note_seq = step_idx;
            }
        }
    }
}

static bool sync_transcript(MarkeeHookKind kind, const JsonValue *event,
                            HookState *st, int max_chars) {
    const char *key = (kind == MARKEE_HOOK_CLAUDE) ? "transcript_path" : "transcriptPath";
    const char *path = json_as_string(json_obj_get(event, key));
    if (!path || !*path) return false;

    TranscriptCtx ctx = {
        .state = st,
        .max_chars = max_chars,
        .saw_new_user_turn = false,
    };
    tail_jsonl_file(path, &st->transcript_offset,
                    (kind == MARKEE_HOOK_CLAUDE) ? claude_transcript_entry : antigravity_transcript_entry,
                    &ctx);
    return ctx.saw_new_user_turn;
}

/* ============================================================================
 * Tool activity classification & self-markee detection
 * ============================================================================ */

static bool is_word_char(char c) {
    return isalnum((unsigned char)c) || c == '_';
}

static bool cmd_invokes_markee_draw(const char *cmd) {
    if (!cmd || !*cmd) return false;
    if (strstr(cmd, "update_status.py") != NULL) return true;

    static const char *const SUBS[] = {
        "say", "notify", "draw", "gif", "timer", "clock", "clear", NULL
    };
    const char *p = cmd;
    while ((p = strstr(p, "markee")) != NULL) {
        bool left_ok = (p == cmd) || !is_word_char(p[-1]);
        const char *q = p + 6;
        if (left_ok && isspace((unsigned char)*q)) {
            while (isspace((unsigned char)*q)) q++;
            for (size_t i = 0; SUBS[i] != NULL; i++) {
                size_t slen = strlen(SUBS[i]);
                if (strncmp(q, SUBS[i], slen) == 0 && !is_word_char(q[slen])) {
                    return true;
                }
            }
        }
        p += 6;
    }
    return false;
}

static void unquote_arg_value(const JsonValue *val, char *out, size_t out_size) {
    if (!out || out_size == 0) return;
    out[0] = '\0';
    const char *s = json_as_string(val);
    if (!s) return;
    while (*s && isspace((unsigned char)*s)) s++;
    size_t len = strlen(s);
    while (len > 0 && isspace((unsigned char)s[len - 1])) len--;
    if (len >= 2 && s[0] == '"' && s[len - 1] == '"') {
        JsonValue *dec = json_parse(s, len, NULL, 0);
        if (dec && dec->type == JSON_STRING) {
            snprintf(out, out_size, "%s", dec->u.sval);
            json_free(dec);
            return;
        }
        json_free(dec);
    }
    if (len >= out_size) len = out_size - 1;
    memcpy(out, s, len);
    out[len] = '\0';
}

static void extract_arg_str(const JsonValue *args, const char *key, bool unquote,
                            char *out, size_t out_size) {
    if (!out || out_size == 0) return;
    out[0] = '\0';
    if (!args || args->type != JSON_OBJECT) return;
    const JsonValue *v = json_obj_get(args, key);
    if (!v) return;
    if (unquote) {
        unquote_arg_value(v, out, out_size);
    } else {
        const char *s = json_as_string(v);
        if (!s) return;
        while (*s && isspace((unsigned char)*s)) s++;
        size_t len = strlen(s);
        while (len > 0 && isspace((unsigned char)s[len - 1])) len--;
        if (len >= out_size) len = out_size - 1;
        memcpy(out, s, len);
        out[len] = '\0';
    }
}

static void copy_str(char *dst, size_t dst_size, const char *src) {
    if (!dst || dst_size == 0) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t len = strlen(src);
    if (len >= dst_size) len = dst_size - 1;
    memcpy(dst, src, len);
    dst[len] = '\0';
}

static void extract_target(const JsonValue *args, const char *const *keys,
                           bool basename_only, bool unquote,
                           char *out, size_t out_size) {
    if (!out || out_size == 0) return;
    out[0] = '\0';
    if (!args || args->type != JSON_OBJECT) return;
    char tmp[HOOK_TEXT_BUF];
    for (size_t i = 0; keys[i] != NULL; i++) {
        extract_arg_str(args, keys[i], unquote, tmp, sizeof(tmp));
        if (tmp[0]) {
            if (basename_only) {
                char base[HOOK_FILE_NAME_BUF];
                extract_basename(tmp, base, sizeof(base));
                copy_str(out, out_size, base[0] ? base : tmp);
            } else {
                copy_str(out, out_size, tmp);
            }
            return;
        }
    }
}

static bool is_self_markee_tool(MarkeeHookKind kind, const char *tname, const JsonValue *targs) {
    if (!tname || !*tname) return false;
    if (strncmp(tname, "markee_", 7) == 0 || strncmp(tname, "mcp__markee__", 13) == 0) {
        return true;
    }
    char cmd[HOOK_TEXT_BUF];
    if (kind == MARKEE_HOOK_CLAUDE && strcmp(tname, "Bash") == 0) {
        extract_arg_str(targs, "command", false, cmd, sizeof(cmd));
        return cmd_invokes_markee_draw(cmd);
    }
    if (kind == MARKEE_HOOK_ANTIGRAVITY && strcmp(tname, "run_command") == 0) {
        extract_arg_str(targs, "CommandLine", true, cmd, sizeof(cmd));
        return cmd_invokes_markee_draw(cmd);
    }
    return false;
}

typedef struct {
    const char *icon;
    const char *color;
    char primary[HOOK_TEXT_BUF];
    char detail[HOOK_TEXT_BUF];
    const char *sound;
} HookView;

static void record_tool_activity(MarkeeHookKind kind, const char *tname, const JsonValue *targs,
                                 const char *error, HookState *st, int max_chars, HookView *view) {
    static const char *const CLAUDE_EXPLORE[] = {
        "Read", "Glob", "Grep", "LS", "WebFetch", "WebSearch",
        "ListMcpResourcesTool", "ReadMcpResourceTool", NULL
    };
    static const char *const CLAUDE_EDIT[] = {
        "Edit", "MultiEdit", "Write", "NotebookEdit", NULL
    };
    static const char *const CLAUDE_CMD[] = { "Bash", NULL };
    static const char *const CLAUDE_AGENT[] = { "Task", "Agent", NULL };

    static const char *const AG_EXPLORE[] = {
        "read_file", "view_file", "view_file_outline", "view_code_item",
        "grep_search", "find_by_name", "list_dir", "codegraph_explore",
        "search_web", "read_url_content", "list_resources", "read_resource", NULL
    };
    static const char *const AG_EDIT[] = {
        "edit_file", "write_file", "replace_file_content",
        "multi_replace_file_content", "write_to_file", NULL
    };
    static const char *const AG_CMD[] = {
        "run_command", "send_command_input", "command_status", NULL
    };
    static const char *const AG_AGENT[] = { "invoke_subagent", "run_workflow", NULL };

    bool is_ag = (kind == MARKEE_HOOK_ANTIGRAVITY);
    const char *const *explore_tools = is_ag ? AG_EXPLORE : CLAUDE_EXPLORE;
    const char *const *edit_tools    = is_ag ? AG_EDIT    : CLAUDE_EDIT;
    const char *const *cmd_tools     = is_ag ? AG_CMD     : CLAUDE_CMD;
    const char *const *agent_tools   = is_ag ? AG_AGENT   : CLAUDE_AGENT;

    if (error && *error) {
        view->icon = "cross";
        view->color = "#ff6644";
        if (tname && *tname) {
            snprintf(view->primary, sizeof(view->primary), "%s: failed", tname);
        } else {
            snprintf(view->primary, sizeof(view->primary), "Tool failed");
        }
        hook_truncate_text(error, max_chars, view->detail, sizeof(view->detail));
        snprintf(st->last_action, sizeof(st->last_action), "%s", view->primary);
        return;
    }

    if (str_in_list(tname, explore_tools)) {
        static const char *const C_PATH_KEYS[] = { "file_path", "path", "notebook_path", NULL };
        static const char *const C_RAW_KEYS[]  = { "pattern", "query", "url", NULL };
        static const char *const A_PATH_KEYS[] = { "Path", "AbsolutePath", "File", "DirectoryPath", "SearchPath", "Uri", NULL };
        static const char *const A_RAW_KEYS[]  = { "Query", "query", "Pattern", "Url", NULL };

        st->reads++;
        char target[HOOK_FILE_NAME_BUF];
        extract_target(targs, is_ag ? A_PATH_KEYS : C_PATH_KEYS, true, is_ag, target, sizeof(target));
        if (!target[0]) {
            extract_target(targs, is_ag ? A_RAW_KEYS : C_RAW_KEYS, false, is_ag, target, sizeof(target));
        }
        push_recent_file(st->read_files, &st->read_files_count, target);
        char fstr[300];
        format_file_list(st->read_files, st->read_files_count, fstr, sizeof(fstr));
        if (fstr[0]) {
            snprintf(view->primary, sizeof(view->primary), "Read %d: %s", st->reads, fstr);
        } else {
            snprintf(view->primary, sizeof(view->primary), "Explored %d", st->reads);
        }
        snprintf(st->last_action, sizeof(st->last_action), "%s", view->primary);
        view->icon = "bolt";
        view->color = "#55ccff";
        snprintf(view->detail, sizeof(view->detail), "%s", best_detail(st));
        return;
    }

    if (str_in_list(tname, edit_tools)) {
        static const char *const C_EDIT_KEYS[] = { "file_path", "notebook_path", "path", NULL };
        static const char *const A_EDIT_KEYS[] = { "Path", "TargetFile", "AbsolutePath", NULL };

        st->edits++;
        char target[HOOK_FILE_NAME_BUF];
        extract_target(targs, is_ag ? A_EDIT_KEYS : C_EDIT_KEYS, true, is_ag, target, sizeof(target));
        push_recent_file(st->edit_files, &st->edit_files_count, target);
        char fstr[300];
        format_file_list(st->edit_files, st->edit_files_count, fstr, sizeof(fstr));
        if (fstr[0]) {
            snprintf(view->primary, sizeof(view->primary), "Edit %d: %s", st->edits, fstr);
        } else {
            snprintf(view->primary, sizeof(view->primary), "Edited %d", st->edits);
        }
        snprintf(st->last_action, sizeof(st->last_action), "%s", view->primary);
        view->icon = "bolt";
        view->color = "#ffb000";
        snprintf(view->detail, sizeof(view->detail), "%s", best_detail(st));
        return;
    }

    if (str_in_list(tname, cmd_tools)) {
        st->cmds++;
        char cmd[HOOK_TEXT_BUF], desc[HOOK_TEXT_BUF];
        extract_arg_str(targs, is_ag ? "CommandLine" : "command", is_ag, cmd, sizeof(cmd));
        extract_arg_str(targs, is_ag ? "toolSummary" : "description", is_ag, desc, sizeof(desc));
        const char *shown = cmd[0] ? cmd : (desc[0] ? desc : tname);
        hook_truncate_text(shown, max_chars, st->last_cmd, sizeof(st->last_cmd));
        snprintf(view->primary, sizeof(view->primary), "Ran: %.480s", shown);
        snprintf(st->last_action, sizeof(st->last_action), "%s", view->primary);
        view->icon = "play";
        view->color = "#44aaff";
        if (cmd[0] && desc[0] && strcasecmp(cmd, desc) != 0) {
            snprintf(view->detail, sizeof(view->detail), "%s", desc);
        } else {
            snprintf(view->detail, sizeof(view->detail), "%s", best_detail(st));
        }
        return;
    }

    /* Checklist updates: TodoWrite (Claude) / update_steps (Antigravity) */
    if ((!is_ag && strcmp(tname, "TodoWrite") == 0) ||
        (is_ag && strcmp(tname, "update_steps") == 0)) {
        const JsonValue *list = json_obj_get(targs, is_ag ? "steps" : "todos");
        const char *active = NULL;
        if (list && list->type == JSON_ARRAY) {
            for (size_t i = 0; i < list->u.arr.count; i++) {
                const JsonValue *item = list->u.arr.items[i];
                if (!item || item->type != JSON_OBJECT) continue;
                const char *status = json_as_string(json_obj_get(item, "status"));
                if (status && strcmp(status, "in_progress") == 0) {
                    if (is_ag) {
                        active = json_as_string(json_obj_get(item, "title"));
                    } else {
                        active = json_as_string(json_obj_get(item, "activeForm"));
                        if (!active || !*active) active = json_as_string(json_obj_get(item, "content"));
                    }
                    if (active && *active) break;
                }
            }
            if (!active || !*active) {
                const char *done_val = is_ag ? "done" : "completed";
                for (size_t i = list->u.arr.count; i > 0; i--) {
                    const JsonValue *item = list->u.arr.items[i - 1];
                    if (!item || item->type != JSON_OBJECT) continue;
                    const char *status = json_as_string(json_obj_get(item, "status"));
                    if (status && strcmp(status, done_val) == 0) {
                        active = json_as_string(json_obj_get(item, is_ag ? "title" : "content"));
                        if (active && *active) break;
                    }
                }
            }
        }
        if (active && *active) {
            hook_truncate_text(active, max_chars, st->current_step, sizeof(st->current_step));
            snprintf(view->primary, sizeof(view->primary), "%s", is_ag ? active : st->current_step);
            snprintf(st->last_action, sizeof(st->last_action), "%s", view->primary);
            view->icon = "bolt";
            view->color = "#ffb000";
            snprintf(view->detail, sizeof(view->detail), "%s", best_detail(st));
            return;
        }
    }

    if (str_in_list(tname, agent_tools)) {
        char role[HOOK_TEXT_BUF];
        extract_arg_str(targs, is_ag ? "Role" : "description", is_ag, role, sizeof(role));
        if (!role[0]) {
            extract_arg_str(targs, is_ag ? "Description" : "subagent_type", is_ag, role, sizeof(role));
        }
        snprintf(view->primary, sizeof(view->primary), "Agent: %.480s", role[0] ? role : tname);
        snprintf(st->last_action, sizeof(st->last_action), "%s", view->primary);
        view->icon = "star";
        view->color = "#33ddff";
        snprintf(view->detail, sizeof(view->detail), "%s", best_detail(st));
        return;
    }

    const char *clean_name = tname ? tname : "";
    if (!is_ag && clean_name[0]) {
        const char *last_dunder = NULL;
        for (const char *p = clean_name; (p = strstr(p, "__")) != NULL; p += 2) {
            last_dunder = p + 2;
        }
        if (last_dunder) clean_name = last_dunder;
    }
    if (clean_name[0]) {
        snprintf(view->primary, sizeof(view->primary), "Ran %s", clean_name);
    } else {
        snprintf(view->primary, sizeof(view->primary), "Working");
    }
    snprintf(st->last_action, sizeof(st->last_action), "%s", view->primary);
    view->icon = "bolt";
    view->color = "#ffb000";
    snprintf(view->detail, sizeof(view->detail), "%s", best_detail(st));
}

/* ============================================================================
 * HTTP client with 2-second timeout & loopback control-socket shortcut
 * ============================================================================ */

static int connect_control_socket(const char *host, const char *port) {
    if (strcmp(host, "127.0.0.1") != 0 && strcmp(host, "::1") != 0 &&
        strcasecmp(host, "localhost") != 0) {
        return -1;
    }
    char *end = NULL;
    long p = strtol(port, &end, 10);
    if (end == port || *end != '\0' || p <= 0 || p > 65535) return -1;
    char path[108];
    if (!ipc_socket_path((uint16_t)p, path, sizeof(path))) return -1;
    int fd = ipc_connect(path);
    if (fd >= 0) {
        struct timeval tv = {.tv_sec = HOOK_HTTP_TIMEOUT_MS / 1000,
                             .tv_usec = (HOOK_HTTP_TIMEOUT_MS % 1000) * 1000};
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    }
    return fd;
}

static int connect_tcp_timeout(const char *host, const char *port, int timeout_ms) {
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, port, &hints, &res) != 0) return -1;

    int fd = -1;
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) continue;

        int flags = fcntl(fd, F_GETFL, 0);
        if (flags >= 0) (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);

        int rc = connect(fd, ai->ai_addr, ai->ai_addrlen);
        bool connected = (rc == 0);
        if (!connected && errno == EINPROGRESS) {
            struct pollfd pfd = {.fd = fd, .events = POLLOUT, .revents = 0};
            if (poll(&pfd, 1, timeout_ms) > 0 && (pfd.revents & POLLOUT)) {
                int so_err = 0;
                socklen_t slen = sizeof(so_err);
                if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) == 0 && so_err == 0) {
                    connected = true;
                }
            }
        }
        if (connected) {
            if (flags >= 0) (void)fcntl(fd, F_SETFL, flags);
            struct timeval tv = {.tv_sec = timeout_ms / 1000,
                                 .tv_usec = (timeout_ms % 1000) * 1000};
            setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
            setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
            break;
        }
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    return fd;
}

static bool send_all_fd(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    while (len > 0) {
        ssize_t n = send(fd, p, len, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        p += (size_t)n;
        len -= (size_t)n;
    }
    return true;
}

/* Perform an HTTP GET/POST. Never writes to stdout or stderr.
 * If out_body is non-NULL, receives a malloc'd NUL-terminated response body on 2xx. */
static bool hook_http_request(const HookRunOpts *opts, const char *method, const char *path,
                              const char *body, size_t body_len,
                              char **out_body, size_t *out_body_len) {
    if (out_body) *out_body = NULL;
    if (out_body_len) *out_body_len = 0;

    int fd = -1;
    if (opts->allow_ipc) {
        fd = connect_control_socket(opts->host, opts->port);
    }
    if (fd < 0) {
        fd = connect_tcp_timeout(opts->host, opts->port, HOOK_HTTP_TIMEOUT_MS);
    }
    if (fd < 0) return false;

    char auth_hdr[320] = {0};
    if (opts->token && *opts->token) {
        int an = snprintf(auth_hdr, sizeof(auth_hdr), "Authorization: Bearer %s\r\n", opts->token);
        if (an <= 0 || (size_t)an >= sizeof(auth_hdr)) {
            close(fd);
            return false;
        }
    }

    bool is_v6 = strchr(opts->host, ':') != NULL;
    char hdr[1024];
    int hlen = snprintf(hdr, sizeof(hdr),
                        "%s %s HTTP/1.1\r\n"
                        "Host: %s%s%s:%s\r\n"
                        "%s"
                        "Content-Length: %zu\r\n"
                        "%s"
                        "Connection: close\r\n"
                        "\r\n",
                        method, path,
                        is_v6 ? "[" : "", opts->host, is_v6 ? "]" : "", opts->port,
                        body ? "Content-Type: application/json\r\n" : "",
                        body_len, auth_hdr);
    if (hlen <= 0 || (size_t)hlen >= sizeof(hdr)) {
        close(fd);
        return false;
    }

    if (!send_all_fd(fd, hdr, (size_t)hlen) ||
        (body && body_len > 0 && !send_all_fd(fd, body, body_len))) {
        close(fd);
        return false;
    }

    size_t cap = 4096, got = 0;
    char *resp = malloc(cap);
    if (!resp) {
        close(fd);
        return false;
    }
    for (;;) {
        if (got + 1 >= cap) {
            if (cap >= HOOK_MAX_HTTP_RESP_BYTES) break;
            size_t ncap = cap * 2;
            if (ncap > HOOK_MAX_HTTP_RESP_BYTES) ncap = HOOK_MAX_HTTP_RESP_BYTES;
            char *nr = realloc(resp, ncap);
            if (!nr) {
                free(resp);
                close(fd);
                return false;
            }
            resp = nr;
            cap = ncap;
        }
        ssize_t n = recv(fd, resp + got, cap - got - 1, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        got += (size_t)n;
    }
    resp[got] = '\0';
    close(fd);

    int status = 0;
    if (sscanf(resp, "HTTP/1.%*d %d", &status) != 1 || status < 200 || status >= 300) {
        free(resp);
        return false;
    }

    if (out_body) {
        char *sep = strstr(resp, "\r\n\r\n");
        const char *rbody = sep ? sep + 4 : "";
        size_t rlen = sep ? (got - (size_t)(rbody - resp)) : 0;
        char *copy = malloc(rlen + 1);
        if (!copy) {
            free(resp);
            return false;
        }
        memcpy(copy, rbody, rlen);
        copy[rlen] = '\0';
        *out_body = copy;
        if (out_body_len) *out_body_len = rlen;
    }

    free(resp);
    return true;
}

/* ============================================================================
 * URL parsing & mDNS cache
 * ============================================================================ */

static bool parse_url_host_port(const char *url, char *host_out, size_t host_sz,
                                char *port_out, size_t port_sz) {
    if (!url || !*url) return false;
    const char *p = url;
    bool is_https = false;
    if (strncasecmp(p, "http://", 7) == 0) {
        p += 7;
    } else if (strncasecmp(p, "https://", 8) == 0) {
        p += 8;
        is_https = true;
    }
    const char *slash = strchr(p, '/');
    size_t auth_len = slash ? (size_t)(slash - p) : strlen(p);
    if (auth_len == 0) return false;

    const char *hstart = p;
    size_t hlen = 0;
    const char *pstart = NULL;
    size_t plen = 0;

    if (*p == '[') {
        /* IPv6 literal: [::1]:7433 */
        const char *rb = memchr(p + 1, ']', auth_len - 1);
        if (!rb) return false;
        hstart = p + 1;
        hlen = (size_t)(rb - hstart);
        if (rb + 1 < p + auth_len && rb[1] == ':') {
            pstart = rb + 2;
            plen = (size_t)((p + auth_len) - pstart);
        }
    } else {
        const char *colon = memchr(p, ':', auth_len);
        if (colon) {
            hlen = (size_t)(colon - p);
            pstart = colon + 1;
            plen = (size_t)((p + auth_len) - pstart);
        } else {
            hlen = auth_len;
        }
    }

    if (hlen == 0 || hlen >= host_sz) return false;
    memcpy(host_out, hstart, hlen);
    host_out[hlen] = '\0';

    if (pstart && plen > 0) {
        if (plen >= port_sz) return false;
        memcpy(port_out, pstart, plen);
        port_out[plen] = '\0';
    } else {
        snprintf(port_out, port_sz, "%s", is_https ? "443" : "80");
    }
    return true;
}

static void mdns_cache_path(char *out, size_t out_size) {
    snprintf(out, out_size, "%s/markee-mdns-cache.json", get_tmp_dir(NULL));
}

static void invalidate_mdns_cache(void) {
    char path[1024];
    mdns_cache_path(path, sizeof(path));
    unlink(path);
}

static bool discover_match_cb(const MarkeeMdnsService *svc, void *ctx) {
    const char *filter = (const char *)ctx;
    if (!filter || !*filter) return true;
    return contains_ci(svc->name, filter) || contains_ci(svc->host, filter);
}

static bool discover_mdns_cached(const char *filter, int timeout_ms, bool allow_cache,
                                 char *host_out, size_t host_sz,
                                 char *port_out, size_t port_sz) {
    char key[128];
    size_t k = 0;
    if (filter) {
        for (const char *p = filter; *p && k + 1 < sizeof(key); p++) {
            key[k++] = (char)tolower((unsigned char)*p);
        }
    }
    key[k] = '\0';

    char cpath[1024];
    mdns_cache_path(cpath, sizeof(cpath));

    if (allow_cache) {
        size_t clen = 0;
        char *raw = read_file_all(cpath, 4096, &clen);
        if (raw) {
            JsonValue *j = json_parse(raw, clen, NULL, 0);
            free(raw);
            if (j && j->type == JSON_OBJECT) {
                const char *ckey = json_as_string(json_obj_get(j, "key"));
                const char *curl = json_as_string(json_obj_get(j, "url"));
                double ts = 0.0;
                if (ckey && strcmp(ckey, key) == 0 &&
                    curl && json_as_double(json_obj_get(j, "ts"), &ts) &&
                    wall_time_now() - ts < HOOK_MDNS_CACHE_TTL_SEC &&
                    parse_url_host_port(curl, host_out, host_sz, port_out, port_sz)) {
                    json_free(j);
                    return true;
                }
            }
            json_free(j);
        }
    }

    MarkeeMdnsService svcs[MARKEE_MDNS_MAX_RESULTS];
    size_t idx = SIZE_MAX;
    (void)mdns_discover_until(svcs, MARKEE_MDNS_MAX_RESULTS, timeout_ms,
                              discover_match_cb, (void *)filter, &idx);
    if (idx == SIZE_MAX) return false;

    const MarkeeMdnsService *picked = &svcs[idx];
    const char *addr = picked->ip[0] ? picked->ip : picked->host;
    if (!addr[0] || picked->port == 0) return false;

    snprintf(host_out, host_sz, "%s", addr);
    snprintf(port_out, port_sz, "%u", (unsigned)picked->port);

    StrBuf sb;
    sb_init(&sb);
    sb_append(&sb, "{\"key\":");
    sb_append_json_str(&sb, key);
    sb_append(&sb, ",\"url\":\"http://");
    sb_append(&sb, host_out);
    sb_appendf(&sb, ":%s\",\"ts\":%.6f}", port_out, wall_time_now());
    if (sb.data && !sb.oom) {
        write_file_atomic(cpath, sb.data, sb.len);
    }
    sb_free(&sb);
    return true;
}

/* ============================================================================
 * Core event handler (shared flow + Claude / Antigravity adapters)
 * ============================================================================ */

static void project_name_from_event(MarkeeHookKind kind, const JsonValue *event,
                                    char *out, size_t out_size) {
    const char *path = json_as_string(json_obj_get(event, "cwd"));
    if ((!path || !*path) && kind == MARKEE_HOOK_ANTIGRAVITY) {
        const JsonValue *ws = json_obj_get(event, "workspacePaths");
        if (ws && ws->type == JSON_ARRAY && ws->u.arr.count > 0) {
            path = json_as_string(ws->u.arr.items[0]);
        }
    }
    char base[128];
    extract_basename(path, base, sizeof(base));
    if (base[0]) {
        snprintf(out, out_size, "%s", base);
    } else {
        snprintf(out, out_size, "%s", (kind == MARKEE_HOOK_CLAUDE) ? "CLAUDE" : "ANTIGRAVITY");
    }
}

static void antigravity_tool_call(const JsonValue *event, const char **name_out,
                                  const JsonValue **args_out) {
    *name_out = "";
    *args_out = NULL;
    const JsonValue *call = json_obj_get(event, "toolCall");
    if (!call || call->type != JSON_OBJECT) return;
    const char *n = json_as_string(json_obj_get(call, "name"));
    if (n) *name_out = n;
    const JsonValue *a = json_obj_get(call, "args");
    if (a && a->type == JSON_OBJECT) *args_out = a;
}

static void build_antigravity_response(const JsonValue *event, char *resp_buf, size_t resp_size) {
    if (!resp_buf || resp_size == 0) return;
    const char *name = event ? json_as_string(json_obj_get(event, "hookEventName")) : NULL;
    if (name && strcmp(name, "Stop") == 0) {
        snprintf(resp_buf, resp_size, "{\"decision\": \"allow\"}");
        return;
    }
    if (name && strcmp(name, "PreToolUse") == 0) {
        const char *tname = "";
        const JsonValue *targs = NULL;
        antigravity_tool_call(event, &tname, &targs);
        snprintf(resp_buf, resp_size, "{\"decision\": \"%s\"}",
                 strcmp(tname, "ask_question") == 0 ? "allow" : "ask");
        return;
    }
    snprintf(resp_buf, resp_size, "{}");
}

static void extract_first_question(const JsonValue *targs, int max_chars, bool strip_xml,
                                   char *out, size_t out_size) {
    out[0] = '\0';
    if (!targs || targs->type != JSON_OBJECT) return;
    const JsonValue *qs = json_obj_get(targs, "questions");
    if (!qs || qs->type != JSON_ARRAY || qs->u.arr.count == 0) return;
    const JsonValue *q0 = qs->u.arr.items[0];
    if (!q0 || q0->type != JSON_OBJECT) return;
    const char *qstr = json_as_string(json_obj_get(q0, "question"));
    if (qstr && *qstr) {
        hook_clean_prose(qstr, max_chars, false, strip_xml, out, out_size);
    }
}

static void parse_info_metrics(const char *info_body, size_t info_len,
                               int *w_out, int *h_out, int *small_h_out, int *prop_h_out) {
    *w_out = 72;
    *h_out = 16;
    *small_h_out = 5;
    *prop_h_out = 9;
    JsonValue *info = json_parse(info_body, info_len, NULL, 0);
    if (!info || info->type != JSON_OBJECT) {
        json_free(info);
        return;
    }
    int w = 0, h = 0;
    if (json_as_int(json_obj_get(info, "width"), &w) && w > 0) *w_out = w;
    if (json_as_int(json_obj_get(info, "height"), &h) && h > 0) *h_out = h;

    const JsonValue *fonts = json_obj_get(info, "fonts");
    if (fonts && fonts->type == JSON_OBJECT) {
        const JsonValue *sm = json_obj_get(fonts, "small");
        int fh = 0;
        if (sm && sm->type == JSON_OBJECT && json_as_int(json_obj_get(sm, "height"), &fh) && fh > 0) {
            *small_h_out = fh;
        }
        const JsonValue *pr = json_obj_get(fonts, "prop");
        if (!pr || pr->type != JSON_OBJECT) pr = json_obj_get(fonts, "medium");
        if (pr && pr->type == JSON_OBJECT && json_as_int(json_obj_get(pr, "height"), &fh) && fh > 0) {
            *prop_h_out = fh;
        }
    }
    json_free(info);
}

bool hook_handle_event_json(const char *stdin_json, size_t stdin_len,
                            const HookRunOpts *opts,
                            char *resp_buf, size_t resp_size) {
    if (resp_buf && resp_size > 0) {
        if (opts && opts->kind == MARKEE_HOOK_ANTIGRAVITY) {
            snprintf(resp_buf, resp_size, "{}");
        } else {
            resp_buf[0] = '\0';
        }
    }
    if (!opts || !stdin_json || stdin_len == 0) return true;

    JsonValue *event = json_parse(stdin_json, stdin_len, NULL, 0);
    if (!event || event->type != JSON_OBJECT) {
        json_free(event);
        return true;
    }

    if (opts->kind == MARKEE_HOOK_ANTIGRAVITY) {
        build_antigravity_response(event, resp_buf, resp_size);
    }

    if (!opts->host || !*opts->host || !opts->port || !*opts->port) {
        json_free(event);
        return true;
    }

    bool is_ag = (opts->kind == MARKEE_HOOK_ANTIGRAVITY);
    const char *ename = json_as_string(json_obj_get(event, is_ag ? "hookEventName" : "hook_event_name"));
    if (!ename || !*ename) {
        json_free(event);
        return true;
    }

    int max_chars = opts->max_chars > 0 ? opts->max_chars : HOOK_DEFAULT_MAX_CHARS;
    int scroll_speed = opts->scroll_speed > 0 ? opts->scroll_speed : HOOK_DEFAULT_SCROLL_SPEED;
    double now = (opts->now_override > 0.0) ? opts->now_override : wall_time_now();

    char project[128];
    project_name_from_event(opts->kind, event, project, sizeof(project));

    const char *sid = json_as_string(json_obj_get(event, is_ag ? "conversationId" : "session_id"));
    char spath[1024];
    state_file_path(opts->kind, sid ? sid : "", opts->state_dir, spath, sizeof(spath));

    HookState st;
    state_load(spath, opts->kind, &st);

    HookView view;
    memset(&view, 0, sizeof(view));
    char counts_tag[64] = {0};
    bool should_draw = false;
    bool is_stop = false;

    if (!is_ag) {
        /* ---------- Claude Code event adapter ---------- */
        if (strcmp(ename, "SessionStart") == 0) {
            state_init_empty(&st, MARKEE_HOOK_CLAUDE);
            state_save(spath, MARKEE_HOOK_CLAUDE, &st);
            view.icon = "star";
            view.color = "#44aaff";
            snprintf(view.primary, sizeof(view.primary), "READY");
            should_draw = true;
        } else if (strcmp(ename, "UserPromptSubmit") == 0) {
            sync_transcript(MARKEE_HOOK_CLAUDE, event, &st, max_chars);
            state_reset_turn(&st, MARKEE_HOOK_CLAUDE, now);
            const char *raw_prompt = json_as_string(json_obj_get(event, "prompt"));
            char prompt[HOOK_TEXT_BUF];
            hook_clean_prose(raw_prompt ? raw_prompt : "", max_chars, false, false, prompt, sizeof(prompt));
            if (prompt[0]) {
                snprintf(st.last_user_input, sizeof(st.last_user_input), "%s", prompt);
            }
            state_save(spath, MARKEE_HOOK_CLAUDE, &st);
            view.icon = "clock";
            view.color = "#ffb000";
            snprintf(view.primary, sizeof(view.primary), "Thinking...");
            snprintf(view.detail, sizeof(view.detail), "%s", prompt);
            should_draw = true;
        } else if (strcmp(ename, "PreToolUse") == 0) {
            const char *tname = json_as_string(json_obj_get(event, "tool_name"));
            if (tname && strcmp(tname, "AskUserQuestion") == 0) {
                const JsonValue *targs = json_obj_get(event, "tool_input");
                extract_first_question(targs, max_chars, false, view.detail, sizeof(view.detail));
                view.icon = "bell";
                view.color = "#ff8833";
                snprintf(view.primary, sizeof(view.primary), "NEEDS YOU");
                view.sound = "chime";
                format_counts_header(&st, counts_tag, sizeof(counts_tag));
                should_draw = true;
            }
        } else if (strcmp(ename, "PostToolUse") == 0 || strcmp(ename, "PostToolUseFailure") == 0) {
            const char *tname = json_as_string(json_obj_get(event, "tool_name"));
            if (!tname) tname = "";
            const JsonValue *targs = json_obj_get(event, "tool_input");
            if (!is_self_markee_tool(MARKEE_HOOK_CLAUDE, tname, targs)) {
                sync_transcript(MARKEE_HOOK_CLAUDE, event, &st, max_chars);
                if (st.turn_start <= 0.0) st.turn_start = now;
                const char *err = json_as_string(json_obj_get(event, "error"));
                if ((!err || !*err) && strcmp(ename, "PostToolUseFailure") == 0) {
                    err = "Tool failed";
                }
                record_tool_activity(MARKEE_HOOK_CLAUDE, tname, targs, err ? err : "",
                                     &st, max_chars, &view);
                state_save(spath, MARKEE_HOOK_CLAUDE, &st);
                format_counts_header(&st, counts_tag, sizeof(counts_tag));
                should_draw = true;
            }
        } else if (strcmp(ename, "Notification") == 0) {
            const char *raw = json_as_string(json_obj_get(event, "message"));
            if (!raw || !*raw) raw = json_as_string(json_obj_get(event, "title"));
            hook_clean_prose(raw ? raw : "", max_chars, false, false, view.detail, sizeof(view.detail));
            view.icon = "bell";
            view.color = "#ff8833";
            snprintf(view.primary, sizeof(view.primary), "NEEDS YOU");
            view.sound = "chime";
            format_counts_header(&st, counts_tag, sizeof(counts_tag));
            should_draw = true;
        } else if (strcmp(ename, "Stop") == 0) {
            sync_transcript(MARKEE_HOOK_CLAUDE, event, &st, max_chars);
            char took[32] = {0};
            if (st.turn_start > 0.0) {
                char el[24];
                hook_elapsed_text(now - st.turn_start, true, el, sizeof(el));
                snprintf(took, sizeof(took), " %s", el);
            }
            format_counts_header(&st, counts_tag, sizeof(counts_tag));
            char summary[HOOK_TEXT_BUF];
            format_turn_summary(&st, summary, sizeof(summary));
            if (!summary[0]) {
                const char *last_msg = json_as_string(json_obj_get(event, "last_assistant_message"));
                if (last_msg && *last_msg) {
                    hook_clean_prose(last_msg, max_chars, false, false, summary, sizeof(summary));
                }
            }
            if (!summary[0] && st.last_note[0]) {
                snprintf(summary, sizeof(summary), "%s", st.last_note);
            }
            view.icon = "check";
            view.color = "#22ee88";
            snprintf(view.primary, sizeof(view.primary), "DONE%s", took);
            snprintf(view.detail, sizeof(view.detail), "%s", summary);
            view.sound = "ding";
            state_reset_turn(&st, MARKEE_HOOK_CLAUDE, 0.0);
            state_save(spath, MARKEE_HOOK_CLAUDE, &st);
            should_draw = true;
            is_stop = true;
        }
    } else {
        /* ---------- Antigravity event adapter ---------- */
        if (strcmp(ename, "SessionStart") == 0) {
            state_init_empty(&st, MARKEE_HOOK_ANTIGRAVITY);
            state_save(spath, MARKEE_HOOK_ANTIGRAVITY, &st);
            view.icon = "star";
            view.color = "#44aaff";
            snprintf(view.primary, sizeof(view.primary), "READY");
            should_draw = true;
        } else if (strcmp(ename, "PreInvocation") == 0) {
            bool new_user_turn = sync_transcript(MARKEE_HOOK_ANTIGRAVITY, event, &st, max_chars);
            const char *raw_in = json_as_string(json_obj_get(event, "lastUserInput"));
            char clean_in[HOOK_TEXT_BUF] = {0};
            if (raw_in && *raw_in) {
                hook_clean_prose(raw_in, max_chars, false, true, clean_in, sizeof(clean_in));
            }
            if (new_user_turn || st.turn_start <= 0.0 ||
                (clean_in[0] && st.last_user_input[0] && strcmp(clean_in, st.last_user_input) != 0)) {
                state_reset_turn(&st, MARKEE_HOOK_ANTIGRAVITY, now);
            }
            if (clean_in[0]) {
                snprintf(st.last_user_input, sizeof(st.last_user_input), "%s", clean_in);
            }
            if (st.turn_start <= 0.0) st.turn_start = now;
            st.last_think_start = now;
            state_save(spath, MARKEE_HOOK_ANTIGRAVITY, &st);

            double elapsed = now - st.turn_start;
            view.icon = "clock";
            view.color = "#ffb000";
            format_counts_header(&st, counts_tag, sizeof(counts_tag));
            if (elapsed >= 2.0) {
                char el[24];
                hook_elapsed_text(elapsed, false, el, sizeof(el));
                snprintf(view.primary, sizeof(view.primary), "Thinking %s", el);
            } else {
                snprintf(view.primary, sizeof(view.primary), "Thinking...");
            }
            snprintf(view.detail, sizeof(view.detail), "%s", best_detail(&st));
            should_draw = true;
        } else if (strcmp(ename, "PreToolUse") == 0) {
            const char *tname = "";
            const JsonValue *targs = NULL;
            antigravity_tool_call(event, &tname, &targs);
            if (strcmp(tname, "ask_question") == 0) {
                extract_first_question(targs, max_chars, true, view.detail, sizeof(view.detail));
                view.icon = "bell";
                view.color = "#ff8833";
                snprintf(view.primary, sizeof(view.primary), "NEEDS YOU");
                view.sound = "chime";
                format_counts_header(&st, counts_tag, sizeof(counts_tag));
                should_draw = true;
            }
        } else if (strcmp(ename, "PostToolUse") == 0) {
            const char *tname = "";
            const JsonValue *targs = NULL;
            antigravity_tool_call(event, &tname, &targs);
            if (!is_self_markee_tool(MARKEE_HOOK_ANTIGRAVITY, tname, targs)) {
                sync_transcript(MARKEE_HOOK_ANTIGRAVITY, event, &st, max_chars);
                if (st.turn_start <= 0.0) st.turn_start = now;
                const char *err = json_as_string(json_obj_get(event, "error"));
                record_tool_activity(MARKEE_HOOK_ANTIGRAVITY, tname, targs, err ? err : "",
                                     &st, max_chars, &view);
                state_save(spath, MARKEE_HOOK_ANTIGRAVITY, &st);
                format_counts_header(&st, counts_tag, sizeof(counts_tag));
                should_draw = true;
            }
        } else if (strcmp(ename, "PostInvocation") == 0) {
            sync_transcript(MARKEE_HOOK_ANTIGRAVITY, event, &st, max_chars);
            double think_dur = (st.last_think_start > 0.0) ? (now - st.last_think_start) : 0.0;
            format_counts_header(&st, counts_tag, sizeof(counts_tag));

            bool has_unshown_note = (st.last_note_seq > st.shown_note_seq) && st.last_note[0];
            bool has_unshown_thought = (st.last_thought_seq > st.shown_thought_seq) && st.last_thought[0];

            if (has_unshown_note) {
                view.icon = "bolt";
                view.color = "#ffb000";
                if (st.last_action[0]) {
                    snprintf(view.primary, sizeof(view.primary), "%s", st.last_action);
                } else if (think_dur >= 2.0) {
                    char el[24];
                    hook_elapsed_text(think_dur, false, el, sizeof(el));
                    snprintf(view.primary, sizeof(view.primary), "Thought %s", el);
                } else {
                    snprintf(view.primary, sizeof(view.primary), "Working");
                }
                snprintf(view.detail, sizeof(view.detail), "%s", st.last_note);
                st.shown_note_seq = st.last_note_seq;
                if (st.last_thought_seq > st.shown_thought_seq) {
                    st.shown_thought_seq = st.last_thought_seq;
                }
                state_save(spath, MARKEE_HOOK_ANTIGRAVITY, &st);
                should_draw = true;
            } else if (has_unshown_thought) {
                view.icon = "clock";
                view.color = "#ffb000";
                if (st.last_action[0]) {
                    snprintf(view.primary, sizeof(view.primary), "%s", st.last_action);
                } else if (think_dur >= 2.0) {
                    char el[24];
                    hook_elapsed_text(think_dur, false, el, sizeof(el));
                    snprintf(view.primary, sizeof(view.primary), "Thought %s", el);
                } else {
                    snprintf(view.primary, sizeof(view.primary), "Thought");
                }
                snprintf(view.detail, sizeof(view.detail), "%s", st.last_thought);
                st.shown_thought_seq = st.last_thought_seq;
                state_save(spath, MARKEE_HOOK_ANTIGRAVITY, &st);
                should_draw = true;
            } else {
                state_save(spath, MARKEE_HOOK_ANTIGRAVITY, &st);
            }
        } else if (strcmp(ename, "Stop") == 0) {
            sync_transcript(MARKEE_HOOK_ANTIGRAVITY, event, &st, max_chars);
            char took[32] = {0};
            if (st.turn_start > 0.0) {
                char el[24];
                hook_elapsed_text(now - st.turn_start, true, el, sizeof(el));
                snprintf(took, sizeof(took), " %s", el);
            }
            format_counts_header(&st, counts_tag, sizeof(counts_tag));
            char summary[HOOK_TEXT_BUF];
            format_turn_summary(&st, summary, sizeof(summary));
            if (!summary[0] && st.last_note[0]) {
                snprintf(summary, sizeof(summary), "%s", st.last_note);
            }

            const char *reason = json_as_string(json_obj_get(event, "terminationReason"));
            const char *err = json_as_string(json_obj_get(event, "error"));
            if ((reason && strcmp(reason, "ERROR") == 0) || (err && *err)) {
                view.icon = "cross";
                view.color = "#ff4455";
                snprintf(view.primary, sizeof(view.primary), "ERROR");
                snprintf(view.detail, sizeof(view.detail), "%s", (err && *err) ? err : summary);
                view.sound = "bell";
            } else if (reason && strcmp(reason, "USER_CANCELED") == 0) {
                view.icon = "pause";
                view.color = "#8899aa";
                snprintf(view.primary, sizeof(view.primary), "CANCELED%s", took);
                snprintf(view.detail, sizeof(view.detail), "%s", summary);
            } else {
                view.icon = "check";
                view.color = "#22ee88";
                snprintf(view.primary, sizeof(view.primary), "DONE%s", took);
                snprintf(view.detail, sizeof(view.detail), "%s", summary);
                view.sound = "ding";
            }
            state_reset_turn(&st, MARKEE_HOOK_ANTIGRAVITY, 0.0);
            state_save(spath, MARKEE_HOOK_ANTIGRAVITY, &st);
            should_draw = true;
            is_stop = true;
        }
    }

    if (!should_draw) {
        json_free(event);
        return true;
    }

    HookRunOpts eff_opts = *opts;
    char retry_host[256] = {0};
    char retry_port[16] = {0};
    char *info_body = NULL;
    size_t info_len = 0;
    if (!hook_http_request(&eff_opts, "GET", "/info", NULL, 0, &info_body, &info_len)) {
        bool recovered = false;
        if (opts->mdns_retry) {
            invalidate_mdns_cache();
            int tmo = opts->discover_timeout_ms > 0 ? opts->discover_timeout_ms : HOOK_MDNS_TIMEOUT_MS;
            if (discover_mdns_cached(opts->discover_filter, tmo, false,
                                     retry_host, sizeof(retry_host),
                                     retry_port, sizeof(retry_port)) &&
                (strcmp(retry_host, opts->host) != 0 || strcmp(retry_port, opts->port) != 0)) {
                eff_opts.host = retry_host;
                eff_opts.port = retry_port;
                recovered = hook_http_request(&eff_opts, "GET", "/info", NULL, 0, &info_body, &info_len);
            }
        }
        if (!recovered) {
            json_free(event);
            return false;
        }
    }

    int w = 72, h = 16, small_h = 5, prop_h = 9;
    parse_info_metrics(info_body, info_len, &w, &h, &small_h, &prop_h);
    free(info_body);

    if (is_ag) {
        int three_line_min = 1 + small_h + 1 + prop_h + 1 + prop_h;
        bool has_three_lines = (h >= three_line_min);

        if ((strcmp(ename, "PostToolUse") == 0 || strcmp(ename, "PreInvocation") == 0) &&
            has_three_lines && view.detail[0]) {
            bool dirty = false;
            if (strcmp(view.detail, st.last_note) == 0 && st.last_note_seq > st.shown_note_seq) {
                st.shown_note_seq = st.last_note_seq;
                if (st.last_thought_seq > st.shown_thought_seq) {
                    st.shown_thought_seq = st.last_thought_seq;
                }
                dirty = true;
            } else if (strcmp(view.detail, st.last_thought) == 0 &&
                       st.last_thought_seq > st.shown_thought_seq) {
                st.shown_thought_seq = st.last_thought_seq;
                dirty = true;
            }
            if (dirty) {
                state_save(spath, MARKEE_HOOK_ANTIGRAVITY, &st);
            }
        }

        if (strcmp(ename, "PostInvocation") == 0 && !has_three_lines && view.detail[0]) {
            snprintf(view.primary, sizeof(view.primary), "%s", view.detail);
            view.detail[0] = '\0';
        }
    }

    char *ops_json = NULL;
    size_t ops_len = 0;
    if (!hook_build_screen_json(project, opts->label ? opts->label : "", counts_tag,
                                view.icon, view.color, view.primary, view.detail,
                                w, h, small_h, prop_h, scroll_speed, max_chars,
                                &ops_json, &ops_len)) {
        json_free(event);
        return false;
    }

    char draw_path[64];
    if (is_stop && opts->clear_after > 0.0) {
        double clamped = opts->clear_after > 86400.0 ? 86400.0 : opts->clear_after;
        snprintf(draw_path, sizeof(draw_path), "/draw?clear_after=%.6g", clamped);
    } else {
        snprintf(draw_path, sizeof(draw_path), "/draw");
    }

    bool ok = hook_http_request(&eff_opts, "POST", draw_path, ops_json, ops_len, NULL, NULL);
    free(ops_json);

    if (ok && view.sound && !eff_opts.mute) {
        char apath[64];
        snprintf(apath, sizeof(apath), "/alert/%s", view.sound);
        (void)hook_http_request(&eff_opts, "POST", apath, "{}", 2, NULL, NULL);
    }

    json_free(event);
    return ok;
}

/* ============================================================================
 * CLI entry point (`markee claude-hook` / `markee antigravity-hook`)
 * ============================================================================ */

static void print_hook_usage(MarkeeHookKind kind, const char *prog, const char *cmd) {
    const char *agent = (kind == MARKEE_HOOK_CLAUDE) ? "Claude Code" : "Google Antigravity";
    printf("Usage: %s %s [options]\n\n"
           "Built-in %s lifecycle hook that reads a hook event JSON object from stdin\n"
           "and updates a running markee LED matrix display (always exits 0).\n\n"
           "Options:\n"
           "  -H, --host <addr>       Server host (default: MARKEE_HOST, config.ini, or 127.0.0.1)\n"
           "  -p, --port <port>       Server TCP port (default: MARKEE_PORT, config.ini, or 7433)\n"
           "      --url <url>         Full markee base URL (e.g. http://127.0.0.1:7433; or MARKEE_URL)\n"
           "      --discover[=NAME]   Auto-discover a LAN markee display via mDNS/Bonjour\n"
           "      --timeout <ms>      mDNS discovery timeout in ms (default: %d)\n"
           "      --token <secret>    Bearer auth token (or MARKEE_TOKEN / config.ini)\n"
           "      --label <name>      Machine/sender label prefix LABEL:PROJECT (or MARKEE_LABEL / config.ini)\n"
           "      --no-label          Suppress label from env or config.ini\n"
           "      --config <path>     Path to markee config.ini\n"
           "      --no-config         Ignore ~/.config/markee/config.ini\n"
           "      --mute              Disable alert sounds\n"
           "      --speed <px/s>      Single-pass scroll speed for overflowing lines (default: %d)\n"
           "      --max-chars <n>     Maximum characters per status line (default: %d)\n"
           "      --clear-after <sec> Auto-clear Stop screen after N seconds (default: %.0f, 0 disables)\n"
           "  -h, --help              Show this help message and exit\n",
           prog, cmd, agent,
           HOOK_MDNS_TIMEOUT_MS, HOOK_DEFAULT_SCROLL_SPEED,
           HOOK_DEFAULT_MAX_CHARS, HOOK_DEFAULT_CLEAR_AFTER);
}

static bool match_opt_val(int argc, char **argv, int *i, const char *name, const char **out) {
    size_t nlen = strlen(name);
    if (strcmp(argv[*i], name) == 0 && *i + 1 < argc) {
        *out = argv[++(*i)];
        return true;
    }
    if (strncmp(argv[*i], name, nlen) == 0 && argv[*i][nlen] == '=') {
        *out = argv[*i] + nlen + 1;
        return true;
    }
    return false;
}

static char *read_stdin_all(size_t *out_len) {
    size_t cap = 4096, len = 0;
    char *buf = malloc(cap);
    if (!buf) return NULL;
    for (;;) {
        if (len + 1 >= cap) {
            if (cap >= HOOK_MAX_STDIN_BYTES) break;
            size_t ncap = cap * 2;
            if (ncap > HOOK_MAX_STDIN_BYTES) ncap = HOOK_MAX_STDIN_BYTES;
            char *nb = realloc(buf, ncap);
            if (!nb) {
                free(buf);
                return NULL;
            }
            buf = nb;
            cap = ncap;
        }
        size_t n = fread(buf + len, 1, cap - len - 1, stdin);
        len += n;
        if (n == 0) break;
    }
    buf[len] = '\0';
    *out_len = len;
    return buf;
}

int hooks_run(MarkeeHookKind kind, int argc, char **argv) {
    const char *prog = (argc > 0 && argv[0]) ? argv[0] : "markee";
    const char *cmd = (argc > 1 && argv[1])
                          ? argv[1]
                          : (kind == MARKEE_HOOK_CLAUDE ? "claude-hook" : "antigravity-hook");

    const char *config_arg = NULL;
    bool no_config = false;
    const char *host_arg = NULL;
    const char *port_arg = NULL;
    const char *url_arg = NULL;
    const char *token_arg = NULL;
    const char *label_arg = NULL;
    bool no_label = false;
    bool use_discover = false;
    const char *discover_filter = NULL;
    int discover_timeout_ms = HOOK_MDNS_TIMEOUT_MS;
    bool mute = false;
    int scroll_speed = HOOK_DEFAULT_SCROLL_SPEED;
    int max_chars = HOOK_DEFAULT_MAX_CHARS;
    double clear_after = HOOK_DEFAULT_CLEAR_AFTER;

    for (int i = 2; i < argc; i++) {
        const char *val = NULL;
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_hook_usage(kind, prog, cmd);
            return 0;
        } else if (strcmp(argv[i], "--no-config") == 0) {
            no_config = true;
        } else if (match_opt_val(argc, argv, &i, "--config", &val)) {
            config_arg = val;
        } else if (match_opt_val(argc, argv, &i, "-H", &val) ||
                   match_opt_val(argc, argv, &i, "--host", &val)) {
            host_arg = val;
        } else if (match_opt_val(argc, argv, &i, "-p", &val) ||
                   match_opt_val(argc, argv, &i, "--port", &val)) {
            port_arg = val;
        } else if (match_opt_val(argc, argv, &i, "--url", &val)) {
            url_arg = val;
        } else if (strcmp(argv[i], "--discover") == 0) {
            use_discover = true;
            if (i + 1 < argc && argv[i + 1][0] != '-') {
                discover_filter = argv[++i];
            }
        } else if (strncmp(argv[i], "--discover=", 11) == 0) {
            use_discover = true;
            discover_filter = argv[i] + 11;
        } else if (match_opt_val(argc, argv, &i, "--timeout", &val)) {
            char *end = NULL;
            long ms = strtol(val, &end, 10);
            if (end != val && *end == '\0' && ms >= 50 && ms <= 10000) {
                discover_timeout_ms = (int)ms;
            }
        } else if (match_opt_val(argc, argv, &i, "--token", &val)) {
            token_arg = val;
        } else if (match_opt_val(argc, argv, &i, "--label", &val)) {
            label_arg = val;
        } else if (strcmp(argv[i], "--no-label") == 0) {
            no_label = true;
        } else if (strcmp(argv[i], "--mute") == 0) {
            mute = true;
        } else if (match_opt_val(argc, argv, &i, "--speed", &val)) {
            char *end = NULL;
            long sp = strtol(val, &end, 10);
            if (end != val && *end == '\0' && sp > 0 && sp <= 1000) {
                scroll_speed = (int)sp;
            }
        } else if (match_opt_val(argc, argv, &i, "--max-chars", &val)) {
            char *end = NULL;
            long mc = strtol(val, &end, 10);
            if (end != val && *end == '\0' && mc > 0 && mc <= 10000) {
                max_chars = (int)mc;
            }
        } else if (match_opt_val(argc, argv, &i, "--clear-after", &val)) {
            char *end = NULL;
            double ca = strtod(val, &end);
            if (end != val && *end == '\0' && isfinite(ca) && ca >= 0.0) {
                clear_after = ca;
            }
        }
    }

    size_t stdin_len = 0;
    char *stdin_data = read_stdin_all(&stdin_len);
    char resp_buf[128] = {0};
    if (kind == MARKEE_HOOK_ANTIGRAVITY) {
        snprintf(resp_buf, sizeof(resp_buf), "{}");
    }

    if (stdin_data && stdin_len > 0) {
        /* Load config.ini best-effort (never fail or print warnings) */
        MarkeeConfig cfg;
        markee_config_defaults(&cfg);
        if (!no_config) {
            char default_path[1024] = {0};
            const char *cpath = config_arg;
            if (!cpath && markee_config_default_path(default_path, sizeof(default_path))) {
                cpath = default_path;
            }
            if (cpath) {
                (void)markee_config_load_file(cpath, &cfg, NULL, NULL, 0);
            }
        }

        const char *env_url = getenv("MARKEE_URL");
        const char *env_host = getenv("MARKEE_HOST");
        const char *env_port = getenv("MARKEE_PORT");
        const char *env_token = getenv("MARKEE_TOKEN");
        const char *env_label = getenv("MARKEE_LABEL");

        char keychain_token[256] = {0};
        const char *token = token_arg
                                ? token_arg
                                : ((env_token && *env_token) ? env_token
                                                             : (cfg.token[0] ? cfg.token : NULL));
        if (!token && !no_config && !config_arg &&
            markee_keychain_get_token(keychain_token, sizeof(keychain_token))) {
            token = keychain_token;
        }
        const char *label = "";
        if (!no_label) {
            if (label_arg) label = label_arg;
            else if (env_label && *env_label) label = env_label;
            else if (cfg.label[0]) label = cfg.label;
        }

        char host_buf[256] = {0};
        char port_buf[16] = {0};
        bool used_mdns = false;
        bool have_target = false;

        const char *cfg_host = (env_host && *env_host) ? env_host : cfg.host;
        char cfg_port[16];
        snprintf(cfg_port, sizeof(cfg_port), "%u", (unsigned)cfg.port);
        const char *eff_port = port_arg ? port_arg : ((env_port && *env_port) ? env_port : cfg_port);

        if (url_arg && *url_arg) {
            have_target = parse_url_host_port(url_arg, host_buf, sizeof(host_buf),
                                              port_buf, sizeof(port_buf));
        } else if (use_discover) {
            used_mdns = true;
            have_target = discover_mdns_cached(discover_filter, discover_timeout_ms, true,
                                               host_buf, sizeof(host_buf),
                                               port_buf, sizeof(port_buf));
        } else if (host_arg && *host_arg) {
            if (strcasecmp(host_arg, "auto") == 0 || strcasecmp(host_arg, "discover") == 0) {
                used_mdns = true;
                have_target = discover_mdns_cached(NULL, discover_timeout_ms, true,
                                                   host_buf, sizeof(host_buf),
                                                   port_buf, sizeof(port_buf));
            } else {
                snprintf(host_buf, sizeof(host_buf), "%s", host_arg);
                snprintf(port_buf, sizeof(port_buf), "%s", eff_port);
                have_target = true;
            }
        } else if (env_url && *env_url) {
            have_target = parse_url_host_port(env_url, host_buf, sizeof(host_buf),
                                              port_buf, sizeof(port_buf));
        } else if (cfg_host && (strcasecmp(cfg_host, "auto") == 0 || strcasecmp(cfg_host, "discover") == 0)) {
            used_mdns = true;
            have_target = discover_mdns_cached(NULL, discover_timeout_ms, true,
                                               host_buf, sizeof(host_buf),
                                               port_buf, sizeof(port_buf));
        } else {
            const char *h = (cfg_host && *cfg_host) ? cfg_host : "127.0.0.1";
            if (strcmp(h, "0.0.0.0") == 0) h = "127.0.0.1";
            else if (strcmp(h, "::") == 0) h = "::1";
            snprintf(host_buf, sizeof(host_buf), "%s", h);
            snprintf(port_buf, sizeof(port_buf), "%s", eff_port);
            have_target = true;
        }

        HookRunOpts opts = {
            .kind = kind,
            .host = have_target ? host_buf : "",
            .port = have_target ? port_buf : "",
            .token = token,
            .label = label,
            .state_dir = NULL,
            .mute = mute,
            .allow_ipc = !used_mdns,
            .mdns_retry = used_mdns,
            .discover_filter = discover_filter,
            .discover_timeout_ms = discover_timeout_ms,
            .scroll_speed = scroll_speed,
            .max_chars = max_chars,
            .clear_after = clear_after,
            .now_override = 0.0,
        };

        (void)hook_handle_event_json(stdin_data, stdin_len, &opts, resp_buf, sizeof(resp_buf));
    }

    free(stdin_data);

    if (kind == MARKEE_HOOK_ANTIGRAVITY) {
        printf("%s\n", resp_buf[0] ? resp_buf : "{}");
    }
    return 0;
}
