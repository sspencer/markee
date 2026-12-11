#define _POSIX_C_SOURCE 200809L

#include "server.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <netinet/in.h>
#include <netdb.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "appq.h"
#include "audio.h"
#include "config.h"
#include "draw.h"
#include "json.h"
#include "log.h"
#include "png_codec.h"
#include "programs.h"
#include "renderer.h"
#include "webui.h"

struct MarkeeServer {
    MarkeeDisplay *disp;
    MarkeeAudio *audio;
    int listen_fd;
    uint16_t port;
    char host[64];
    pthread_mutex_t auth_lock;
    char auth_token[256];
    atomic_bool running;
    atomic_int active_clients;
    pthread_mutex_t clients_lock;
    pthread_cond_t clients_cond;
    int client_fds[MARKEE_MAX_CLIENTS];
    pthread_t accept_thread;
    /* Local control socket (see ipc.h): trusted, so it skips the token and Origin checks. */
    atomic_int local_fd;
    char local_path[108];
    bool local_owned;
    MarkeeAppQueue *appq;  /* main-thread actions (window raise, markee:// URLs); may be NULL */
};

typedef struct {
    MarkeeServer *srv;
    int client_fd;
    int slot;
    bool trusted;  /* connected over the local control socket */
} ClientCtx;

typedef struct {
    char method[16];
    char path[256];
    char query[512];
    char content_type[128];
    char accept[128];
    char authorization[320];
    char origin[256];
    char host[256];
    size_t content_length;
    bool has_content_length;
    bool chunked;
    bool expect_continue;
    bool keep_alive;
    uint8_t *body;
    size_t body_len;
} HttpRequest;

static bool send_all(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    while (len > 0) {
        ssize_t n = send(fd, p, len, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        p += (size_t)n;
        len -= (size_t)n;
    }
    return true;
}

static bool send_response_ex(int fd, int status, const char *status_text,
                             const char *content_type, const void *body, size_t body_len,
                             bool keep_alive, const char *extra_headers) {
    char header[768];
    int hlen = snprintf(header, sizeof(header),
                        "HTTP/1.1 %d %s\r\n"
                        "Content-Type: %s\r\n"
                        "Content-Length: %zu\r\n"
                        "Access-Control-Allow-Origin: *\r\n"
                        "Access-Control-Allow-Methods: GET, POST, PUT, DELETE, OPTIONS\r\n"
                        "Access-Control-Allow-Headers: Content-Type, Accept, Authorization\r\n"
                        "Connection: %s\r\n"
                        "%s"
                        "\r\n",
                        status, status_text, content_type, body_len,
                        keep_alive ? "keep-alive" : "close",
                        extra_headers ? extra_headers : "");
    if (hlen <= 0 || (size_t)hlen >= sizeof(header)) return false;
    if (!send_all(fd, header, (size_t)hlen)) return false;
    if (body && body_len > 0) {
        if (!send_all(fd, body, body_len)) return false;
    }
    return true;
}

static bool send_response(int fd, int status, const char *status_text,
                          const char *content_type, const void *body, size_t body_len,
                          bool keep_alive) {
    return send_response_ex(fd, status, status_text, content_type, body, body_len,
                            keep_alive, NULL);
}

static bool send_json(int fd, int status, const char *status_text,
                      const char *json, bool keep_alive) {
    return send_response(fd, status, status_text, "application/json",
                         json, strlen(json), keep_alive);
}

/* Send {"error":"<msg>"} with msg JSON-escaped. */
static bool send_error(int fd, int status, const char *status_text, const char *msg,
                       bool keep_alive) {
    char esc[512];
    char json[600];
    json_escape(msg, esc, sizeof(esc));
    snprintf(json, sizeof(json), "{\"error\":\"%s\"}", esc);
    return send_json(fd, status, status_text, json, keep_alive);
}

/* Case-insensitive substring check */
static bool contains_ci(const char *haystack, const char *needle) {
    if (!haystack || !needle || !*needle) return false;
    size_t nlen = strlen(needle);
    for (const char *p = haystack; *p; p++) {
        if (strncasecmp(p, needle, nlen) == 0) return true;
    }
    return false;
}

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* URL-decode src[0..len) into out ('+' -> space, %XX -> byte). Invalid escapes are kept
 * literally. Returns false if the decoded value does not fit in out. */
static bool url_decode(const char *src, size_t len, char *out, size_t out_size) {
    size_t o = 0;
    for (size_t i = 0; i < len; i++) {
        char c = src[i];
        if (c == '+') {
            c = ' ';
        } else if (c == '%' && i + 2 < len) {
            int hi = hex_val(src[i + 1]);
            int lo = hex_val(src[i + 2]);
            if (hi >= 0 && lo >= 0) {
                c = (char)((hi << 4) | lo);
                i += 2;
            }
        }
        if (o + 1 >= out_size) return false;
        out[o++] = c;
    }
    out[o] = '\0';
    return true;
}

/* Extract and URL-decode a query parameter value from "a=1&b=2".
 * Returns false if the key is absent or its decoded value does not fit in out. */
/* Copy src into dst, truncating to fit (always NUL-terminated). */
static void copy_truncated(char *dst, size_t dst_size, const char *src) {
    if (!dst || dst_size == 0) return;
    size_t n = src ? strlen(src) : 0;
    if (n >= dst_size) n = dst_size - 1;
    if (n) memcpy(dst, src, n);
    dst[n] = '\0';
}

static bool query_get(const char *query, const char *key, char *out, size_t out_size) {
    if (!query || !key || !out || out_size == 0) return false;
    size_t klen = strlen(key);
    const char *p = query;
    while (*p) {
        const char *amp = strchr(p, '&');
        size_t seg_len = amp ? (size_t)(amp - p) : strlen(p);
        if (seg_len > klen && strncmp(p, key, klen) == 0 && p[klen] == '=') {
            return url_decode(p + klen + 1, seg_len - klen - 1, out, out_size);
        }
        if (!amp) break;
        p = amp + 1;
    }
    return false;
}

static bool parse_int_param(const char *s, int *out) {
    if (!s || !*s || !out) return false;
    char *end = NULL;
    errno = 0;
    long v = strtol(s, &end, 10);
    if (end == s || *end != '\0' || errno == ERANGE || v < INT_MIN || v > INT_MAX) return false;
    *out = (int)v;
    return true;
}

/* Parse a color from a (URL-decoded) query parameter or JSON string using the same rules
 * as /draw: hex with optional '#' or '0x' prefix, 3 or 6 digits, or a named color. */
static bool parse_color_param(const char *s, MarkeeColor *out) {
    if (!s || !out) return false;
    return draw_parse_color_string(s, out);
}

static bool parse_color_rgb(const char *s, uint8_t *r, uint8_t *g, uint8_t *b) {
    MarkeeColor c;
    if (!parse_color_param(s, &c)) return false;
    *r = c.r;
    *g = c.g;
    *b = c.b;
    return true;
}

/* Parse a request body as JSON. Returns NULL if there is no body or it is not valid JSON.
 * Caller frees with json_free(). */
static JsonValue *parse_body_json(const uint8_t *body, size_t len) {
    if (!body || len == 0) return NULL;
    return json_parse((const char *)body, len, NULL, 0);
}

/* Read an integer member from a JSON object. Accepts only whole numbers. */
static bool json_member_int(const JsonValue *obj, const char *key, int *out) {
    if (!obj || obj->type != JSON_OBJECT) return false;
    const JsonValue *v = json_obj_get(obj, key);
    double d = 0.0;
    if (!v || !json_as_double(v, &d)) return false;
    if (d != (double)(long)d || d < -2147483648.0 || d > 2147483647.0) return false;
    *out = (int)d;
    return true;
}

/* Buffered reader for persistent HTTP connections */
typedef struct {
    int fd;
    uint8_t buf[65536];
    size_t len;
    size_t pos;
    bool overflow; /* set when a line exceeded the caller's buffer */
} SockReader;

static bool reader_fill(SockReader *r) {
    if (r->pos > 0) {
        if (r->pos < r->len) {
            memmove(r->buf, r->buf + r->pos, r->len - r->pos);
            r->len -= r->pos;
        } else {
            r->len = 0;
        }
        r->pos = 0;
    }
    if (r->fd < 0) return false;
    if (r->len >= sizeof(r->buf)) return false;
    for (;;) {
        ssize_t n = recv(r->fd, r->buf + r->len, sizeof(r->buf) - r->len, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        r->len += (size_t)n;
        return true;
    }
}

static bool reader_read_exact(SockReader *r, uint8_t *dst, size_t count) {
    size_t got = 0;
    while (got < count) {
        size_t avail = r->len - r->pos;
        if (avail > 0) {
            size_t take = count - got;
            if (take > avail) take = avail;
            memcpy(dst + got, r->buf + r->pos, take);
            r->pos += take;
            got += take;
        } else {
            if (!reader_fill(r)) return false;
        }
    }
    return true;
}

static bool reader_read_line(SockReader *r, char *out, size_t max_len) {
    size_t n = 0;
    for (;;) {
        while (r->pos < r->len) {
            char c = (char)r->buf[r->pos++];
            if (c == '\n') {
                if (n > 0 && out[n - 1] == '\r') n--;
                out[n] = '\0';
                return true;
            }
            if (n + 1 >= max_len) {
                r->overflow = true;
                return false;
            }
            out[n++] = c;
        }
        if (!reader_fill(r)) return false;
    }
}

static bool read_chunked_body(SockReader *r, uint8_t **out_buf, size_t *out_len) {
    size_t cap = 4096;
    size_t total = 0;
    uint8_t *buf = malloc(cap + 1);
    if (!buf) return false;

    char line[128];
    for (;;) {
        if (!reader_read_line(r, line, sizeof(line))) {
            free(buf);
            return false;
        }
        char *semi = strchr(line, ';');
        if (semi) *semi = '\0';

        if (!isxdigit((unsigned char)line[0])) {
            free(buf);
            return false;
        }
        char *end = NULL;
        errno = 0;
        unsigned long chunk_size = strtoul(line, &end, 16);
        while (end && (*end == ' ' || *end == '\t')) end++;
        if (end == line || *end != '\0' || errno == ERANGE) {
            free(buf);
            return false;
        }
        if (chunk_size == 0) {
            while (reader_read_line(r, line, sizeof(line)) && line[0] != '\0') {}
            buf[total] = '\0';
            *out_buf = buf;
            *out_len = total;
            return true;
        }
        if (chunk_size > MARKEE_MAX_BODY_BYTES || chunk_size > MARKEE_MAX_BODY_BYTES - total) {
            free(buf);
            return false;
        }
        if (total + chunk_size > cap) {
            while (cap < total + chunk_size) cap *= 2;
            if (cap > MARKEE_MAX_BODY_BYTES) cap = MARKEE_MAX_BODY_BYTES;
            uint8_t *nbuf = realloc(buf, cap + 1);
            if (!nbuf) {
                free(buf);
                return false;
            }
            buf = nbuf;
        }
        if (!reader_read_exact(r, buf + total, (size_t)chunk_size)) {
            free(buf);
            return false;
        }
        total += (size_t)chunk_size;
        if (!reader_read_line(r, line, sizeof(line))) {
            free(buf);
            return false;
        }
    }
}

#define READ_OK 1
#define READ_EOF 0
#define READ_BAD -1
#define READ_URI_TOO_LONG -2
#define READ_TOO_LARGE -3

/* Read one HTTP request. Returns READ_OK, READ_EOF (clean close / timeout),
 * READ_BAD (protocol or size error), READ_URI_TOO_LONG, or READ_TOO_LARGE. */
static int read_http_request(SockReader *r, HttpRequest *req) {
    memset(req, 0, sizeof(*req));
    r->overflow = false;

    char line[1024];
    if (!reader_read_line(r, line, sizeof(line))) {
        return r->overflow ? READ_URI_TOO_LONG : READ_EOF;
    }
    if (line[0] == '\0') {
        if (!reader_read_line(r, line, sizeof(line))) {
            return r->overflow ? READ_URI_TOO_LONG : READ_EOF;
        }
    }

    char method[32] = {0};
    char target[1024] = {0};
    char version[32] = {0};
    if (sscanf(line, "%31s %1023s %31s", method, target, version) != 3 ||
        strncmp(version, "HTTP/1.", 7) != 0 || strlen(method) >= sizeof(req->method)) {
        return READ_BAD;
    }
    copy_truncated(req->method, sizeof(req->method), method);

    req->keep_alive = (strcmp(version, "HTTP/1.1") == 0);

    char *q = strchr(target, '?');
    if (q) {
        *q = '\0';
        if (strlen(q + 1) >= sizeof(req->query)) return READ_URI_TOO_LONG;
        copy_truncated(req->query, sizeof(req->query), q + 1);
    }
    if (strlen(target) >= sizeof(req->path)) return READ_URI_TOO_LONG;
    copy_truncated(req->path, sizeof(req->path), target);

    size_t header_bytes = strlen(line);
    for (;;) {
        if (!reader_read_line(r, line, sizeof(line))) return READ_BAD;
        header_bytes += strlen(line) + 2;
        if (header_bytes > MARKEE_MAX_HEADER_BYTES) return -1;
        if (line[0] == '\0') break;

        char *colon = strchr(line, ':');
        if (!colon) continue;
        *colon = '\0';
        char *val = colon + 1;
        while (*val == ' ' || *val == '\t') val++;

        if (strcasecmp(line, "Content-Length") == 0) {
            char *end = NULL;
            unsigned long cl = strtoul(val, &end, 10);
            if (end == val) return READ_BAD;
            if (cl > MARKEE_MAX_BODY_BYTES) return READ_TOO_LARGE;
            req->content_length = (size_t)cl;
            req->has_content_length = true;
        } else if (strcasecmp(line, "Content-Type") == 0) {
            snprintf(req->content_type, sizeof(req->content_type), "%s", val);
        } else if (strcasecmp(line, "Accept") == 0) {
            snprintf(req->accept, sizeof(req->accept), "%s", val);
        } else if (strcasecmp(line, "Authorization") == 0) {
            snprintf(req->authorization, sizeof(req->authorization), "%s", val);
        } else if (strcasecmp(line, "Origin") == 0) {
            snprintf(req->origin, sizeof(req->origin), "%s", val);
        } else if (strcasecmp(line, "Host") == 0) {
            snprintf(req->host, sizeof(req->host), "%s", val);
        } else if (strcasecmp(line, "Connection") == 0) {
            if (contains_ci(val, "close")) req->keep_alive = false;
            else if (contains_ci(val, "keep-alive")) req->keep_alive = true;
        } else if (strcasecmp(line, "Expect") == 0) {
            if (contains_ci(val, "100-continue")) req->expect_continue = true;
        } else if (strcasecmp(line, "Transfer-Encoding") == 0) {
            if (contains_ci(val, "chunked")) req->chunked = true;
        }
    }

    if (req->expect_continue && r->fd >= 0) {
        const char *cont = "HTTP/1.1 100 Continue\r\n\r\n";
        if (!send_all(r->fd, cont, strlen(cont))) return -1;
    }

    if (req->chunked) {
        if (!read_chunked_body(r, &req->body, &req->body_len)) return -1;
    } else if (req->has_content_length && req->content_length > 0) {
        req->body = malloc(req->content_length + 1);
        if (!req->body) return -1;
        if (!reader_read_exact(r, req->body, req->content_length)) {
            free(req->body);
            req->body = NULL;
            return -1;
        }
        req->body[req->content_length] = '\0';
        req->body_len = req->content_length;
    }

    return 1;
}

/* Color for /fill and /pixel, from (in order): ?color=, ?r=&g=&b=, JSON "color", JSON r/g/b.
 * body_json may be NULL. */
static bool extract_rgb_params(const HttpRequest *req, const JsonValue *body_json,
                               uint8_t *r, uint8_t *g, uint8_t *b) {
    char val[64];
    if (query_get(req->query, "color", val, sizeof(val))) {
        return parse_color_rgb(val, r, g, b);
    }
    int ri = 0, gi = 0, bi = 0;
    bool have = false;
    if (query_get(req->query, "r", val, sizeof(val)) && parse_int_param(val, &ri) &&
        query_get(req->query, "g", val, sizeof(val)) && parse_int_param(val, &gi) &&
        query_get(req->query, "b", val, sizeof(val)) && parse_int_param(val, &bi)) {
        have = true;
    } else if (body_json && body_json->type == JSON_OBJECT) {
        const JsonValue *jcol = json_obj_get(body_json, "color");
        if (jcol) {
            const char *s = json_as_string(jcol);
            return s ? parse_color_rgb(s, r, g, b) : false;
        }
        have = json_member_int(body_json, "r", &ri) &&
               json_member_int(body_json, "g", &gi) &&
               json_member_int(body_json, "b", &bi);
    }
    if (!have) return false;
    if (ri < 0 || ri > 255 || gi < 0 || gi > 255 || bi < 0 || bi > 255) return false;
    *r = (uint8_t)ri;
    *g = (uint8_t)gi;
    *b = (uint8_t)bi;
    return true;
}

/* Known paths and the methods each supports (used for 405 + Allow). */
typedef struct {
    const char *path;
    const char *allow;
} RouteMethods;

static const RouteMethods KNOWN_ROUTES[] = {
    {"/",           "GET, OPTIONS"},
    {"/ui",         "GET, OPTIONS"},
    {"/ui/",        "GET, OPTIONS"},
    {"/info",       "GET, OPTIONS"},
    {"/api/info",   "GET, OPTIONS"},
    {"/frame",      "GET, POST, PUT, DELETE, OPTIONS"},
    {"/api/frame",  "GET, POST, PUT, DELETE, OPTIONS"},
    {"/frame.png",  "GET, POST, PUT, OPTIONS"},
    {"/frame.rgb",  "GET, POST, PUT, OPTIONS"},
    {"/animate",        "GET, POST, PUT, DELETE, OPTIONS"},
    {"/api/animate",    "GET, POST, PUT, DELETE, OPTIONS"},
    {"/animate/pause",  "POST, OPTIONS"},
    {"/animate/resume", "POST, OPTIONS"},
    {"/animate/speed",  "POST, PUT, OPTIONS"},
    {"/clear",      "POST, OPTIONS"},
    {"/fill",       "POST, OPTIONS"},
    {"/pixel",      "GET, POST, PUT, OPTIONS"},
    {"/draw",       "POST, PUT, OPTIONS"},
    {"/api/draw",   "POST, PUT, OPTIONS"},
    {"/notify",     "GET, POST, PUT, DELETE, OPTIONS"},
    {"/api/notify", "GET, POST, PUT, DELETE, OPTIONS"},
    {"/monochrome", "GET, POST, PUT, DELETE, OPTIONS"},
    {"/mono",       "GET, POST, PUT, DELETE, OPTIONS"},
    {"/brightness", "GET, POST, PUT, OPTIONS"},
    {"/idle",       "GET, POST, PUT, DELETE, OPTIONS"},
    {"/demo",       "POST, OPTIONS"},
    {"/run",        "GET, POST, OPTIONS"},
    {"/window/raise", "POST, OPTIONS"},
    {"/url",        "POST, OPTIONS"},
    {"/alert",      "GET, POST, OPTIONS"},
    {"/api/alert",  "GET, POST, OPTIONS"},
    {"/alerts",     "GET, OPTIONS"},
    {"/api/alerts", "GET, OPTIONS"},
    {"/events",         "GET, POST, OPTIONS"},
    {"/api/events",     "GET, POST, OPTIONS"},
    {"/record",         "GET, POST, DELETE, OPTIONS"},
    {"/api/record",     "GET, POST, DELETE, OPTIONS"},
    {"/debug/tick",     "POST, OPTIONS"},
    {"/api/debug/tick", "POST, OPTIONS"},
};

/* If path is "/alert/<seg>" or "/api/alert/<seg>" (single segment), return pointer to <seg>. */
static const char *alert_path_segment(const char *path) {
    const char *seg = NULL;
    if (strncmp(path, "/alert/", 7) == 0) {
        seg = path + 7;
    } else if (strncmp(path, "/api/alert/", 11) == 0) {
        seg = path + 11;
    }
    if (!seg || !*seg || strchr(seg, '/') != NULL) return NULL;
    return seg;
}

static const char *route_allow(const char *path) {
    for (size_t i = 0; i < sizeof(KNOWN_ROUTES) / sizeof(KNOWN_ROUTES[0]); i++) {
        if (strcmp(path, KNOWN_ROUTES[i].path) == 0) return KNOWN_ROUTES[i].allow;
    }
    const char *seg = alert_path_segment(path);
    if (seg && audio_parse_alert_id(seg) > 0) {
        return "POST, OPTIONS";
    }
    return NULL;
}

/* Parse optional volume (0..100) from query ?volume= or JSON object "volume".
 * Sets *out_vol (defaults to 100 when omitted). Returns false if present but invalid. */
static bool extract_alert_volume(const HttpRequest *req, const JsonValue *body_json, int *out_vol) {
    *out_vol = 100;
    char val[32];
    if (query_get(req->query, "volume", val, sizeof(val))) {
        int v = -1;
        if (!parse_int_param(val, &v) || v < 0 || v > 100) return false;
        *out_vol = v;
        return true;
    }
    if (body_json && body_json->type == JSON_OBJECT) {
        const JsonValue *jv = json_obj_get(body_json, "volume");
        if (jv) {
            int v = -1;
            if (!json_member_int(body_json, "volume", &v) || v < 0 || v > 100) return false;
            *out_vol = v;
            return true;
        }
    }
    return true;
}

/* Parse an alert sound ID from a JSON value (integer 1..N or string "1".."N" / name). */
static int parse_alert_json_value(const JsonValue *v) {
    if (!v) return 0;
    if (v->type == JSON_NUMBER) {
        double d = v->u.nval;
        if (d == (double)(long)d && d >= 1.0 && d <= (double)MARKEE_ALERT_COUNT) {
            return (int)d;
        }
        return 0;
    }
    if (v->type == JSON_STRING) {
        return audio_parse_alert_id(v->u.sval);
    }
    return 0;
}

static bool extract_transition_params(const HttpRequest *req,
                                      MarkeeTransitionType *out_type, int *out_ms) {
    *out_type = MARKEE_TRANS_NONE;
    *out_ms = 250;
    char val[32];
    if (query_get(req->query, "transition", val, sizeof(val))) {
        if (!display_parse_transition(val, out_type)) return false;
    }
    if (query_get(req->query, "transition_ms", val, sizeof(val))) {
        int ms = 0;
        if (!parse_int_param(val, &ms) || ms < 50 || ms > 5000) return false;
        *out_ms = ms;
    }
    return true;
}

static int format_event_json(const MarkeeEvent *ev, char *out, size_t out_size) {
    char esc[96];
    json_escape(ev->detail, esc, sizeof(esc));
    if (ev->x >= 0 && ev->y >= 0) {
        return snprintf(out, out_size,
                        "{\"id\":%llu,\"type\":\"%s\",\"x\":%d,\"y\":%d,\"detail\":\"%s\"}",
                        (unsigned long long)ev->id,
                        display_event_type_name(ev->type),
                        ev->x, ev->y, esc);
    }
    return snprintf(out, out_size,
                    "{\"id\":%llu,\"type\":\"%s\",\"detail\":\"%s\"}",
                    (unsigned long long)ev->id,
                    display_event_type_name(ev->type),
                    esc);
}

static bool const_time_eq(const char *a, const char *b) {
    if (!a || !b) return false;
    size_t la = strlen(a), lb = strlen(b);
    size_t n = la > lb ? la : lb;
    unsigned char diff = (unsigned char)(la != lb);
    for (size_t i = 0; i < n; i++) {
        unsigned char ca = i < la ? (unsigned char)a[i] : 0;
        unsigned char cb = i < lb ? (unsigned char)b[i] : 0;
        diff |= (unsigned char)(ca ^ cb);
    }
    return diff == 0;
}

static bool request_authorized(MarkeeServer *srv, const HttpRequest *req) {
    if (!srv) return true;
    char expected[sizeof(srv->auth_token)];
    pthread_mutex_lock(&srv->auth_lock);
    memcpy(expected, srv->auth_token, sizeof(expected));
    pthread_mutex_unlock(&srv->auth_lock);
    if (expected[0] == '\0') return true;
    if (strncasecmp(req->authorization, "Bearer ", 7) == 0) {
        const char *tok = req->authorization + 7;
        while (*tok == ' ' || *tok == '\t') tok++;
        if (const_time_eq(tok, expected)) return true;
    }
    char qtok[256];
    if (query_get(req->query, "token", qtok, sizeof(qtok)) &&
        const_time_eq(qtok, expected)) {
        return true;
    }
    return false;
}

/* An /events request that asks for a Server-Sent Events stream instead of a JSON list. */
static bool is_sse_request(const HttpRequest *req) {
    char val[32];
    return contains_ci(req->accept, "text/event-stream") ||
           (query_get(req->query, "stream", val, sizeof(val)) &&
            strcmp(val, "0") != 0 && strcasecmp(val, "false") != 0) ||
           (query_get(req->query, "format", val, sizeof(val)) && strcasecmp(val, "sse") == 0);
}

/* Without a token, any web page the user visits could drive the display through open CORS.
 * So browser requests (they carry Origin) must come from a loopback page or from markee's own
 * origin (the /ui page). Non-browser clients send no Origin and are unaffected.
 * shortcut: a DNS-rebinding page has Origin == Host and passes; set --token on shared machines. */
static bool origin_allowed(MarkeeServer *srv, const HttpRequest *req) {
    if (!srv || req->origin[0] == '\0') return true;
    pthread_mutex_lock(&srv->auth_lock);
    bool has_token = srv->auth_token[0] != '\0';
    pthread_mutex_unlock(&srv->auth_lock);
    if (has_token) return true; /* the token check guards instead */

    const char *o = req->origin;
    if (strncasecmp(o, "http://", 7) == 0) o += 7;
    else if (strncasecmp(o, "https://", 8) == 0) o += 8;
    else return false; /* "null" (sandboxed iframes, file://) and other schemes */
    if (req->host[0] && strcasecmp(o, req->host) == 0) return true;

    static const char *const loopback[] = {"localhost", "127.0.0.1", "[::1]"};
    for (size_t i = 0; i < sizeof(loopback) / sizeof(loopback[0]); i++) {
        size_t n = strlen(loopback[i]);
        if (strncasecmp(o, loopback[i], n) == 0 && (o[n] == '\0' || o[n] == ':')) return true;
    }
    return false;
}

static bool handle_info_and_ui(MarkeeServer *srv, int fd, const HttpRequest *req) {
    MarkeeDisplay *disp = srv->disp;
    bool ka = req->keep_alive;

    /* GET /ui: embedded single-page Web Playground */
    if (strcmp(req->method, "GET") == 0 &&
        (strcmp(req->path, "/ui") == 0 || strcmp(req->path, "/ui/") == 0)) {
        size_t html_len = 0;
        const char *html = webui_html(&html_len);
        send_response(fd, 200, "OK", "text/html; charset=utf-8", html, html_len, ka);
        return true;
    }

    /* GET / or GET /info */
    if (strcmp(req->method, "GET") == 0 &&
        (strcmp(req->path, "/") == 0 || strcmp(req->path, "/info") == 0 ||
         strcmp(req->path, "/api/info") == 0)) {
        double phys_w_in = (double)MARKEE_MATRIX_WIDTH_INCHES *
                           ((double)disp->width / (double)MARKEE_DEFAULT_WIDTH);
        bool mono = false;
        uint8_t mr = 0, mg = 0, mb = 0;
        display_get_monochrome(disp, &mono, &mr, &mg, &mb);
        char mono_json[16];
        if (mono) {
            snprintf(mono_json, sizeof(mono_json), "\"#%02x%02x%02x\"", mr, mg, mb);
        } else {
            snprintf(mono_json, sizeof(mono_json), "null");
        }
        MarkeeWindowInfo win;
        display_get_window_info(disp, &win);
        char window_json[384];
        if (win.valid) {
            char ddpi[16];
            if (win.detected_dpi > 0.0f) {
                snprintf(ddpi, sizeof(ddpi), "%.1f", (double)win.detected_dpi);
            } else {
                snprintf(ddpi, sizeof(ddpi), "null");
            }
            char wid[16];
            if (win.window_id != 0u) {
                snprintf(wid, sizeof(wid), "%u", (unsigned)win.window_id);
            } else {
                snprintf(wid, sizeof(wid), "null");
            }
            snprintf(window_json, sizeof(window_json),
                     "{\"window_w\":%d,\"window_h\":%d,\"x\":%d,\"y\":%d,"
                     "\"zoom\":%.2f,\"dpi\":%.1f,\"detected_dpi\":%s,\"borderless\":%s,"
                     "\"monitor_w\":%d,\"monitor_h\":%d,\"monitor_width_mm\":%d,"
                     "\"window_id\":%s}",
                     win.window_w, win.window_h, win.x, win.y,
                     (double)win.zoom, (double)win.dpi, ddpi, win.borderless ? "true" : "false",
                     win.monitor_w, win.monitor_h, win.monitor_width_mm, wid);
        } else {
            snprintf(window_json, sizeof(window_json), "null");
        }
        char fake_json[32];
        if (display_fake_time_enabled(disp)) {
            snprintf(fake_json, sizeof(fake_json), "%.0f", display_clock(disp, 0.0) * 1000.0);
        } else {
            snprintf(fake_json, sizeof(fake_json), "null");
        }
        MarkeePixelShape pshape = (win.pixel_shape >= 0 && win.pixel_shape < MARKEE_PIXEL_COUNT)
                                      ? (MarkeePixelShape)win.pixel_shape
                                      : MARKEE_PIXEL_SQUARE;
        char json[1700];
        snprintf(json, sizeof(json),
                 "{\"name\":\"markee\","
                 "\"width\":%d,"
                 "\"height\":%d,"
                 "\"bits_per_pixel\":24,"
                 "\"raw_frame_bytes\":%zu,"
                 "\"refresh_hz\":%d,"
                 "\"physical_width_inches\":%.2f,"
                 "\"brightness\":%u,"
                 "\"monochrome\":%s,"
                 "\"pixel_shape\":\"%s\","
                 "\"demo_active\":%s,"
                 "\"animation_active\":%s,"
                 "\"frames_received\":%llu,"
                 "\"audio_ready\":%s,"
                 "\"alert_sounds\":%d,"
                 "\"window\":%s,"
                 "\"fake_time_ms\":%s,"
                 "\"fonts\":{"
                   "\"small\":{\"height\":5,\"cap_height\":5,\"descender\":0,\"advance\":4,\"aliases\":[\"3x5\",\"4x6\"]},"
                   "\"medium\":{\"height\":9,\"cap_height\":7,\"descender\":2,\"advance\":6,\"aliases\":[\"5x7\",\"6x8\",\"default\"]},"
                   "\"prop\":{\"height\":9,\"cap_height\":7,\"descender\":2,\"advance\":null,\"aliases\":[\"proportional\",\"compact\"]},"
                   "\"large\":{\"height\":11,\"cap_height\":9,\"descender\":2,\"advance\":9,\"aliases\":[\"8x11\",\"8x8\",\"bold\"]}"
                 "}}",
                 disp->width, disp->height, disp->frame_bytes,
                 MARKEE_REFRESH_HZ, phys_w_in,
                 (unsigned)display_get_brightness(disp),
                 mono_json,
                 renderer_pixel_shape_name(pshape),
                 display_is_demo_active(disp) ? "true" : "false",
                 display_is_gif_active(disp) ? "true" : "false",
                 (unsigned long long)display_get_frames_received(disp),
                 audio_is_ready(srv->audio) ? "true" : "false",
                 MARKEE_ALERT_COUNT, window_json, fake_json);
        send_json(fd, 200, "OK", json, ka);
        return true;
    }

    return false;
}

/* Largest window GET /frame?rendered=1 will rasterize (64 MB of RGBA). */
#define RENDERED_FRAME_MAX_PIXELS (16 * 1024 * 1024)

/* GET /frame?rendered=1: the whole window (case, bezel, LED shapes) as an RGBA PNG, drawn in software
 * from the settings main publishes, so it works in --headless too. */
static void send_rendered_frame(MarkeeDisplay *disp, int fd, bool ka) {
    MarkeeWindowInfo w;
    display_get_window_info(disp, &w);
    MarkeePixelShape shape = (w.pixel_shape >= 0 && w.pixel_shape < MARKEE_PIXEL_COUNT)
                                 ? (MarkeePixelShape)w.pixel_shape : MARKEE_PIXEL_SQUARE;
    MarkeeLayout L = renderer_compute_layout(disp->width, disp->height, w.zoom, shape, w.dpi, 0, 0);
    L.case_theme = (w.case_theme >= 0 && w.case_theme < MARKEE_CASE_COUNT)
                       ? (MarkeeCaseTheme)w.case_theme : (MarkeeCaseTheme)0;
    L.borderless = w.borderless;
    renderer_apply_borderless_margins(&L);
    if (L.window_w <= 0 || L.window_h <= 0 ||
        (long long)L.window_w * L.window_h > RENDERED_FRAME_MAX_PIXELS) {
        char err[160];
        snprintf(err, sizeof(err), "{\"error\":\"rendered window %dx%d is larger than %d pixels\"}",
                 L.window_w, L.window_h, RENDERED_FRAME_MAX_PIXELS);
        send_json(fd, 400, "Bad Request", err, ka);
        return;
    }

    uint8_t *rgb = malloc(disp->frame_bytes);
    uint8_t brightness = 100;
    uint8_t *rgba = NULL;
    if (rgb && display_snapshot(disp, rgb, disp->frame_bytes, &brightness)) {
        struct timespec now = {0, 0};
        clock_gettime(CLOCK_MONOTONIC, &now);
        rgba = renderer_render_rgba(&L, rgb, brightness, (double)now.tv_sec + (double)now.tv_nsec * 1e-9);
    }
    free(rgb);

    uint8_t *png = NULL;
    size_t png_len = 0;
    bool ok = false;
    if (rgba) {
        pthread_mutex_lock(&disp->png_lock);
        ok = png_encode(rgba, L.window_w, L.window_h, 4, &png, &png_len);
        pthread_mutex_unlock(&disp->png_lock);
        free(rgba);
    }
    if (!ok || !png) {
        free(png);
        send_json(fd, 500, "Internal Server Error", "{\"error\":\"failed to render frame\"}", ka);
        return;
    }
    send_response(fd, 200, "OK", "image/png", png, png_len, ka);
    free(png);
}

static bool handle_frame_io(MarkeeServer *srv, int fd, const HttpRequest *req) {
    MarkeeDisplay *disp = srv->disp;
    bool ka = req->keep_alive;

    /* GET /frame, /frame.png, /frame.rgb, /api/frame */
    if (strcmp(req->method, "GET") == 0 &&
        (strcmp(req->path, "/frame") == 0 || strcmp(req->path, "/frame.png") == 0 ||
         strcmp(req->path, "/frame.rgb") == 0 || strcmp(req->path, "/api/frame") == 0)) {
        char fmt[32] = {0};
        bool want_raw = (strcmp(req->path, "/frame.rgb") == 0) ||
                        (query_get(req->query, "format", fmt, sizeof(fmt)) &&
                         (strcasecmp(fmt, "raw") == 0 || strcasecmp(fmt, "rgb") == 0)) ||
                        contains_ci(req->accept, "application/octet-stream");

        char rv[16] = {0};
        if (query_get(req->query, "rendered", rv, sizeof(rv))) {
            bool on = strcmp(rv, "1") == 0 || strcasecmp(rv, "true") == 0;
            if (!on && strcmp(rv, "0") != 0 && strcasecmp(rv, "false") != 0) {
                send_json(fd, 400, "Bad Request",
                          "{\"error\":\"rendered must be 1, 0, true or false\"}", ka);
                return true;
            }
            if (on && want_raw) {
                send_json(fd, 400, "Bad Request",
                          "{\"error\":\"rendered=1 returns PNG only; drop format=raw or /frame.rgb\"}", ka);
                return true;
            }
            if (on) {
                send_rendered_frame(disp, fd, ka);
                return true;
            }
        }

        if (want_raw) {
            uint8_t *raw = malloc(disp->frame_bytes);
            if (!raw) {
                send_json(fd, 500, "Internal Server Error",
                          "{\"error\":\"out of memory\"}", ka);
                return true;
            }
            display_get_raw_rgb(disp, raw, disp->frame_bytes);
            send_response(fd, 200, "OK", "application/octet-stream", raw, disp->frame_bytes, ka);
            free(raw);
            return true;
        }

        uint8_t *png = NULL;
        size_t png_len = 0;
        if (display_encode_png(disp, &png, &png_len) != MARKEE_OK) {
            send_json(fd, 500, "Internal Server Error",
                      "{\"error\":\"failed to encode PNG\"}", ka);
            return true;
        }
        send_response(fd, 200, "OK", "image/png", png, png_len, ka);
        display_free_buffer(png);
        return true;
    }

    /* POST or PUT /frame, /frame.png, /frame.rgb, /api/frame */
    if ((strcmp(req->method, "POST") == 0 || strcmp(req->method, "PUT") == 0) &&
        (strcmp(req->path, "/frame") == 0 || strcmp(req->path, "/frame.png") == 0 ||
         strcmp(req->path, "/frame.rgb") == 0 || strcmp(req->path, "/api/frame") == 0)) {
        if (!req->body || req->body_len == 0) {
            char err[192];
            snprintf(err, sizeof(err),
                     "{\"error\":\"empty body; send a %dx%d PNG or %zu raw RGB bytes\"}",
                     disp->width, disp->height, disp->frame_bytes);
            send_json(fd, 400, "Bad Request", err, ka);
            return true;
        }

        bool is_raw_path = (strcmp(req->path, "/frame.rgb") == 0);
        bool is_png_payload = display_has_png_magic(req->body, req->body_len);

        if (!is_raw_path && (is_png_payload || contains_ci(req->content_type, "image/png") ||
                             strcmp(req->path, "/frame.png") == 0)) {
            int aw = 0, ah = 0;
            MarkeeResult res = display_load_png(disp, req->body, req->body_len, &aw, &ah);
            if (res == MARKEE_OK) {
                char ok[128];
                snprintf(ok, sizeof(ok),
                         "{\"ok\":true,\"format\":\"png\",\"width\":%d,\"height\":%d}",
                         disp->width, disp->height);
                send_json(fd, 200, "OK", ok, ka);
                return true;
            }
            char err[192];
            if (res == MARKEE_ERR_WRONG_DIMENSIONS) {
                snprintf(err, sizeof(err),
                         "{\"error\":\"expected %dx%d PNG, got %dx%d\"}",
                         disp->width, disp->height, aw, ah);
            } else {
                snprintf(err, sizeof(err), "{\"error\":\"invalid PNG data\"}");
            }
            send_json(fd, 400, "Bad Request", err, ka);
            return true;
        }

        /* Raw 24-bit RGB payload (W * H * 3 bytes) */
        if (req->body_len == disp->frame_bytes) {
            display_set_raw_rgb(disp, req->body, req->body_len, true);
            char ok[128];
            snprintf(ok, sizeof(ok),
                     "{\"ok\":true,\"format\":\"rgb24\",\"width\":%d,\"height\":%d}",
                     disp->width, disp->height);
            send_json(fd, 200, "OK", ok, ka);
            return true;
        }

        char err[192];
        snprintf(err, sizeof(err),
                 "{\"error\":\"expected %dx%d PNG or %zu raw RGB bytes, got %zu bytes\"}",
                 disp->width, disp->height, disp->frame_bytes, req->body_len);
        send_json(fd, 400, "Bad Request", err, ka);
        return true;
    }

    return false;
}

static bool handle_animate(MarkeeServer *srv, int fd, const HttpRequest *req) {
    MarkeeDisplay *disp = srv->disp;
    bool ka = req->keep_alive;

    /* POST /animate/pause or /animate/resume */
    if (strcmp(req->method, "POST") == 0 &&
        (strcmp(req->path, "/animate/pause") == 0 || strcmp(req->path, "/animate/resume") == 0)) {
        bool paused = (strcmp(req->path, "/animate/pause") == 0);
        display_set_gif_paused(disp, paused);
        char json[96];
        snprintf(json, sizeof(json), "{\"ok\":true,\"paused\":%s}", paused ? "true" : "false");
        send_json(fd, 200, "OK", json, ka);
        return true;
    }

    /* POST or PUT /animate/speed */
    if ((strcmp(req->method, "POST") == 0 || strcmp(req->method, "PUT") == 0) &&
        strcmp(req->path, "/animate/speed") == 0) {
        double spd = 0.0;
        bool ok = false;
        char val[32];
        if (query_get(req->query, "value", val, sizeof(val)) ||
            query_get(req->query, "speed", val, sizeof(val))) {
            char *end = NULL;
            spd = strtod(val, &end);
            if (end != val && *end == '\0' && spd >= 0.1 && spd <= 10.0) ok = true;
        } else if (req->body && req->body_len > 0) {
            JsonValue *bj = parse_body_json(req->body, req->body_len);
            if (bj && bj->type == JSON_NUMBER) {
                spd = bj->u.nval;
                if (spd >= 0.1 && spd <= 10.0) ok = true;
            } else if (bj && bj->type == JSON_OBJECT) {
                const JsonValue *jv = json_obj_get(bj, "speed");
                if (!jv) jv = json_obj_get(bj, "value");
                if (jv && json_as_double(jv, &spd) && spd >= 0.1 && spd <= 10.0) ok = true;
            }
            json_free(bj);
        }
        if (!ok) {
            send_json(fd, 400, "Bad Request",
                      "{\"error\":\"speed must be a number in 0.1..10.0\"}", ka);
            return true;
        }
        display_set_gif_speed(disp, spd);
        char json[96];
        snprintf(json, sizeof(json), "{\"ok\":true,\"speed\":%.2f}", spd);
        send_json(fd, 200, "OK", json, ka);
        return true;
    }

    /* GET /animate or /api/animate */
    if (strcmp(req->method, "GET") == 0 &&
        (strcmp(req->path, "/animate") == 0 || strcmp(req->path, "/api/animate") == 0)) {
        MarkeeGifStatus st;
        if (display_get_gif_status(disp, &st)) {
            char json[360];
            snprintf(json, sizeof(json),
                     "{\"active\":true,\"paused\":%s,\"speed\":%.2f,"
                     "\"width\":%d,\"height\":%d,"
                     "\"source_width\":%d,\"source_height\":%d,"
                     "\"frames\":%zu,\"current_frame\":%zu,"
                     "\"duration_ms\":%llu,\"loop\":%d,"
                     "\"fill\":\"#%02x%02x%02x\"}",
                     st.paused ? "true" : "false", st.speed,
                     disp->width, disp->height,
                     st.src_width, st.src_height,
                     st.frame_count, st.current_frame,
                     (unsigned long long)st.total_duration_ms,
                     st.loop_count,
                     st.fill_r, st.fill_g, st.fill_b);
            send_json(fd, 200, "OK", json, ka);
        } else {
            send_json(fd, 200, "OK", "{\"active\":false}", ka);
        }
        return true;
    }

    /* DELETE /animate or /api/animate */
    if (strcmp(req->method, "DELETE") == 0 &&
        (strcmp(req->path, "/animate") == 0 || strcmp(req->path, "/api/animate") == 0)) {
        display_stop_gif(disp);
        send_json(fd, 200, "OK", "{\"ok\":true,\"active\":false}", ka);
        return true;
    }

    /* POST or PUT /animate or /api/animate: animated or static GIF payload */
    if ((strcmp(req->method, "POST") == 0 || strcmp(req->method, "PUT") == 0) &&
        (strcmp(req->path, "/animate") == 0 || strcmp(req->path, "/api/animate") == 0)) {
        if (!req->body || req->body_len == 0) {
            send_json(fd, 400, "Bad Request",
                      "{\"error\":\"empty body; send a GIF image payload\"}", ka);
            return true;
        }

        int loop_override = -1;
        char loop_val[32];
        if (query_get(req->query, "loop", loop_val, sizeof(loop_val))) {
            int lv = -1;
            if (!parse_int_param(loop_val, &lv) || lv < 0) {
                send_json(fd, 400, "Bad Request",
                          "{\"error\":\"loop must be a non-negative integer (0 = infinite)\"}",
                          ka);
                return true;
            }
            loop_override = lv;
        }

        MarkeeGifFitMode fit = MARKEE_GIF_FIT_CROP;
        char fit_val[32];
        if (query_get(req->query, "fit", fit_val, sizeof(fit_val))) {
            if (!gif_parse_fit_mode(fit_val, &fit)) {
                send_json(fd, 400, "Bad Request",
                          "{\"error\":\"fit must be 'crop', 'contain', or 'stretch'\"}", ka);
                return true;
            }
        }

        double speed = 1.0;
        char spd_val[32];
        if (query_get(req->query, "speed", spd_val, sizeof(spd_val))) {
            char *end = NULL;
            double d = strtod(spd_val, &end);
            if (end == spd_val || *end != '\0' || !(d >= 0.1 && d <= 10.0)) {
                send_json(fd, 400, "Bad Request",
                          "{\"error\":\"speed must be a number in 0.1..10.0\"}", ka);
                return true;
            }
            speed = d;
        }

        uint8_t fill_r = 0, fill_g = 0, fill_b = 0;
        char fill_val[64];
        if (query_get(req->query, "fill", fill_val, sizeof(fill_val))) {
            if (!parse_color_rgb(fill_val, &fill_r, &fill_g, &fill_b)) {
                send_json(fd, 400, "Bad Request",
                          "{\"error\":\"invalid fill color (expected RRGGBB, 0xRRGGBB, RGB, or color name)\"}",
                          ka);
                return true;
            }
        }

        MarkeeGifStatus st;
        char err[256] = {0};
        if (display_load_gif_ex(disp, req->body, req->body_len, loop_override, fit, speed,
                                fill_r, fill_g, fill_b,
                                &st, err, sizeof(err)) != MARKEE_OK) {
            send_error(fd, 400, "Bad Request", err[0] ? err : "invalid GIF data", ka);
            return true;
        }

        char json[360];
        snprintf(json, sizeof(json),
                 "{\"ok\":true,\"format\":\"gif\",\"width\":%d,\"height\":%d,"
                 "\"source_width\":%d,\"source_height\":%d,"
                 "\"frames\":%zu,\"duration_ms\":%llu,\"loop\":%d,"
                 "\"speed\":%.2f,\"fill\":\"#%02x%02x%02x\",\"active\":%s}",
                 disp->width, disp->height,
                 st.src_width, st.src_height,
                 st.frame_count,
                 (unsigned long long)st.total_duration_ms,
                 st.loop_count,
                 st.speed,
                 st.fill_r, st.fill_g, st.fill_b,
                 st.active ? "true" : "false");
        send_json(fd, 200, "OK", json, ka);
        return true;
    }

    return false;
}

static bool handle_pixel_ops(MarkeeServer *srv, int fd, const HttpRequest *req) {
    MarkeeDisplay *disp = srv->disp;
    bool ka = req->keep_alive;

    /* DELETE /frame or POST /clear */
    if ((strcmp(req->method, "DELETE") == 0 &&
         (strcmp(req->path, "/frame") == 0 || strcmp(req->path, "/api/frame") == 0)) ||
        (strcmp(req->method, "POST") == 0 && strcmp(req->path, "/clear") == 0)) {
        display_clear(disp, true);
        send_json(fd, 200, "OK", "{\"ok\":true}", ka);
        return true;
    }

    /* POST /fill */
    if (strcmp(req->method, "POST") == 0 && strcmp(req->path, "/fill") == 0) {
        uint8_t r = 0, g = 0, b = 0;
        JsonValue *bj = parse_body_json(req->body, req->body_len);
        bool got = extract_rgb_params(req, bj, &r, &g, &b);
        json_free(bj);
        if (!got) {
            send_json(fd, 400, "Bad Request",
                      "{\"error\":\"provide ?color=(RRGGBB, 0xRRGGBB, RGB, or name), ?r=..&g=..&b=.., or JSON {color} / {r,g,b}\"}",
                      ka);
            return true;
        }
        display_fill(disp, r, g, b, true);
        char json[128];
        snprintf(json, sizeof(json),
                 "{\"ok\":true,\"r\":%u,\"g\":%u,\"b\":%u,\"hex\":\"#%02x%02x%02x\"}",
                 r, g, b, r, g, b);
        send_json(fd, 200, "OK", json, ka);
        return true;
    }

    /* GET /pixel?x=..&y=.. */
    if (strcmp(req->method, "GET") == 0 && strcmp(req->path, "/pixel") == 0) {
        char xv[32], yv[32];
        int x = -1, y = -1;
        if (!query_get(req->query, "x", xv, sizeof(xv)) || !parse_int_param(xv, &x) ||
            !query_get(req->query, "y", yv, sizeof(yv)) || !parse_int_param(yv, &y)) {
            send_json(fd, 400, "Bad Request",
                      "{\"error\":\"provide integer query parameters x and y\"}", ka);
            return true;
        }
        uint8_t r = 0, g = 0, b = 0;
        if (display_get_pixel(disp, x, y, &r, &g, &b) != MARKEE_OK) {
            char err[128];
            snprintf(err, sizeof(err),
                     "{\"error\":\"pixel coordinates out of range (0..%d, 0..%d)\"}",
                     disp->width - 1, disp->height - 1);
            send_json(fd, 400, "Bad Request", err, ka);
            return true;
        }
        char json[128];
        snprintf(json, sizeof(json),
                 "{\"x\":%d,\"y\":%d,\"r\":%u,\"g\":%u,\"b\":%u,\"hex\":\"#%02x%02x%02x\"}",
                 x, y, r, g, b, r, g, b);
        send_json(fd, 200, "OK", json, ka);
        return true;
    }

    /* POST or PUT /pixel */
    if ((strcmp(req->method, "POST") == 0 || strcmp(req->method, "PUT") == 0) &&
        strcmp(req->path, "/pixel") == 0) {
        char xv[32], yv[32];
        int x = -1, y = -1;
        bool has_xy = (query_get(req->query, "x", xv, sizeof(xv)) && parse_int_param(xv, &x) &&
                       query_get(req->query, "y", yv, sizeof(yv)) && parse_int_param(yv, &y));
        JsonValue *bj = parse_body_json(req->body, req->body_len);
        if (!has_xy) {
            has_xy = json_member_int(bj, "x", &x) && json_member_int(bj, "y", &y);
        }
        uint8_t r = 0, g = 0, b = 0;
        bool got = has_xy && extract_rgb_params(req, bj, &r, &g, &b);
        json_free(bj);
        if (!got) {
            send_json(fd, 400, "Bad Request",
                      "{\"error\":\"provide x, y and color (RRGGBB, 0xRRGGBB, RGB, name, or r,g,b)\"}", ka);
            return true;
        }
        if (display_set_pixel(disp, x, y, r, g, b, true) != MARKEE_OK) {
            char err[128];
            snprintf(err, sizeof(err),
                     "{\"error\":\"pixel coordinates out of range (0..%d, 0..%d)\"}",
                     disp->width - 1, disp->height - 1);
            send_json(fd, 400, "Bad Request", err, ka);
            return true;
        }
        char json[128];
        snprintf(json, sizeof(json),
                 "{\"ok\":true,\"x\":%d,\"y\":%d,\"r\":%u,\"g\":%u,\"b\":%u}",
                 x, y, r, g, b);
        send_json(fd, 200, "OK", json, ka);
        return true;
    }

    return false;
}

static bool handle_draw_and_notify(MarkeeServer *srv, int fd, const HttpRequest *req) {
    MarkeeDisplay *disp = srv->disp;
    bool ka = req->keep_alive;

    /* POST or PUT /draw (and /api/draw): JSON array of one or more draw ops (optional ?ttl=<sec> or ?clear_after=<sec>) */
    if ((strcmp(req->method, "POST") == 0 || strcmp(req->method, "PUT") == 0) &&
        (strcmp(req->path, "/draw") == 0 || strcmp(req->path, "/api/draw") == 0)) {
        if (!req->body || req->body_len == 0) {
            send_json(fd, 400, "Bad Request",
                      "{\"error\":\"empty body; send a JSON array of one or more draw operations\"}", ka);
            return true;
        }
        double ttl_sec = 0.0;
        char ttl_val[32];
        if (query_get(req->query, "ttl", ttl_val, sizeof(ttl_val))) {
            char *end = NULL;
            double d = strtod(ttl_val, &end);
            if (end == ttl_val || *end != '\0' || !(d >= 0.0 && d <= 86400.0)) {
                send_json(fd, 400, "Bad Request",
                          "{\"error\":\"ttl must be a number in 0..86400 seconds\"}", ka);
                return true;
            }
            ttl_sec = d;
        }
        double clear_after_sec = 0.0;
        char clear_val[32];
        if (query_get(req->query, "clear_after", clear_val, sizeof(clear_val))) {
            char *end = NULL;
            double d = strtod(clear_val, &end);
            if (end == clear_val || *end != '\0' || !(d >= 0.0 && d <= 86400.0)) {
                send_json(fd, 400, "Bad Request",
                          "{\"error\":\"clear_after must be a number in 0..86400 seconds\"}", ka);
                return true;
            }
            clear_after_sec = d;
        }
        if (ttl_sec > 0.0 && clear_after_sec > 0.0) {
            send_json(fd, 400, "Bad Request",
                      "{\"error\":\"ttl and clear_after cannot be used together\"}", ka);
            return true;
        }
        MarkeeTransitionType tr_type = MARKEE_TRANS_NONE;
        int tr_ms = 250;
        if (!extract_transition_params(req, &tr_type, &tr_ms)) {
            send_json(fd, 400, "Bad Request",
                      "{\"error\":\"invalid transition (fade, dip, slide-left, slide-right, slide-up, slide-down, wipe, wipe-left, wipe-up, wipe-down, split, center-out, blinds, dissolve) or transition_ms (50..5000)\"}",
                      ka);
            return true;
        }
        uint8_t *tr_from = NULL;
        if (tr_type != MARKEE_TRANS_NONE) {
            tr_from = malloc(disp->frame_bytes);
            if (tr_from) display_capture_transition_from(disp, tr_from);
        }

        int executed = 0;
        char err[256] = {0};
        if (!draw_exec_json_ex(disp, (const char *)req->body, req->body_len,
                               ttl_sec, clear_after_sec,
                               &executed, err, sizeof(err))) {
            free(tr_from);
            send_error(fd, 400, "Bad Request", err[0] ? err : "invalid draw request", ka);
            return true;
        }
        if (tr_from) {
            display_activate_transition(disp, tr_from, tr_type, tr_ms);
            free(tr_from);
        }
        char json[160];
        if (ttl_sec > 0.0) {
            snprintf(json, sizeof(json), "{\"ok\":true,\"ops\":%d,\"ttl_sec\":%.2f}", executed, ttl_sec);
        } else if (clear_after_sec > 0.0) {
            snprintf(json, sizeof(json), "{\"ok\":true,\"ops\":%d,\"clear_after_sec\":%.2f}", executed, clear_after_sec);
        } else {
            snprintf(json, sizeof(json), "{\"ok\":true,\"ops\":%d}", executed);
        }
        send_json(fd, 200, "OK", json, ka);
        return true;
    }

    /* GET /notify or /api/notify */
    if (strcmp(req->method, "GET") == 0 &&
        (strcmp(req->path, "/notify") == 0 || strcmp(req->path, "/api/notify") == 0)) {
        double ttl = 0.0, rem = 0.0;
        if (display_get_notify_status(disp, &ttl, &rem)) {
            char json[128];
            snprintf(json, sizeof(json),
                     "{\"active\":true,\"ttl_sec\":%.2f,\"remaining_sec\":%.2f}", ttl, rem);
            send_json(fd, 200, "OK", json, ka);
        } else {
            send_json(fd, 200, "OK", "{\"active\":false}", ka);
        }
        return true;
    }

    /* DELETE /notify or /api/notify: dismiss active notification and restore prior display */
    if (strcmp(req->method, "DELETE") == 0 &&
        (strcmp(req->path, "/notify") == 0 || strcmp(req->path, "/api/notify") == 0)) {
        bool dismissed = display_notify_dismiss(disp);
        char json[96];
        snprintf(json, sizeof(json), "{\"ok\":true,\"dismissed\":%s}",
                 dismissed ? "true" : "false");
        send_json(fd, 200, "OK", json, ka);
        return true;
    }

    /* POST or PUT /notify or /api/notify: transient notification banner or draw batch with TTL */
    if ((strcmp(req->method, "POST") == 0 || strcmp(req->method, "PUT") == 0) &&
        (strcmp(req->path, "/notify") == 0 || strcmp(req->path, "/api/notify") == 0)) {
        double ttl_sec = 5.0;
        char val[256];
        if (query_get(req->query, "ttl", val, sizeof(val))) {
            char *end = NULL;
            double d = strtod(val, &end);
            if (end == val || *end != '\0' || !(d > 0.0) || d > 86400.0) {
                send_json(fd, 400, "Bad Request",
                          "{\"error\":\"ttl must be > 0 and <= 86400 seconds\"}", ka);
                return true;
            }
            ttl_sec = d;
        }

        JsonValue *bj = parse_body_json(req->body, req->body_len);
        if (bj && bj->type == JSON_ARRAY) {
            /* Arbitrary /draw array with TTL */
            json_free(bj);
            int executed = 0;
            char err[256] = {0};
            if (!draw_exec_json_ttl(disp, (const char *)req->body, req->body_len, ttl_sec,
                                    &executed, err, sizeof(err))) {
                send_error(fd, 400, "Bad Request", err[0] ? err : "invalid notify draw batch", ka);
                return true;
            }
            char json[128];
            snprintf(json, sizeof(json), "{\"ok\":true,\"ops\":%d,\"ttl_sec\":%.2f}",
                     executed, ttl_sec);
            send_json(fd, 200, "OK", json, ka);
            return true;
        }

        char text[256] = {0};
        char color[64] = "warmwhite";
        char bg[64] = "black";
        char border[64] = {0};
        char font[32] = "6x8";
        bool has_scroll_opt = false;
        bool scroll_opt = false;
        double speed = 28.0;
        int sound_id = 0;
        int volume = 100;

        if (query_get(req->query, "text", val, sizeof(val))) {
            copy_truncated(text, sizeof(text), val);
        }
        if (query_get(req->query, "color", val, sizeof(val))) {
            copy_truncated(color, sizeof(color), val);
        }
        if (query_get(req->query, "bg", val, sizeof(val))) {
            copy_truncated(bg, sizeof(bg), val);
        }
        if (query_get(req->query, "border", val, sizeof(val))) {
            copy_truncated(border, sizeof(border), val);
        }
        if (query_get(req->query, "font", val, sizeof(val))) {
            copy_truncated(font, sizeof(font), val);
        }
        if (query_get(req->query, "sound", val, sizeof(val))) {
            sound_id = audio_parse_alert_id(val);
            if (sound_id <= 0) {
                json_free(bj);
                send_json(fd, 400, "Bad Request",
                          "{\"error\":\"sound must be 1..3 or ding, chime, bell\"}", ka);
                return true;
            }
        }
        if (!extract_alert_volume(req, bj, &volume)) {
            json_free(bj);
            send_json(fd, 400, "Bad Request",
                      "{\"error\":\"volume must be an integer 0..100\"}", ka);
            return true;
        }

        if (bj && bj->type == JSON_OBJECT) {
            const char *s;
            if (!text[0] && (s = json_as_string(json_obj_get(bj, "text"))) != NULL) {
                if (strlen(s) >= sizeof(text)) {
                    json_free(bj);
                    send_json(fd, 400, "Bad Request", "{\"error\":\"text must be at most 255 bytes\"}", ka);
                    return true;
                }
                snprintf(text, sizeof(text), "%s", s);
            }
            if ((s = json_as_string(json_obj_get(bj, "color"))) != NULL) {
                snprintf(color, sizeof(color), "%s", s);
            }
            if ((s = json_as_string(json_obj_get(bj, "bg"))) != NULL) {
                snprintf(bg, sizeof(bg), "%s", s);
            }
            if ((s = json_as_string(json_obj_get(bj, "border"))) != NULL) {
                snprintf(border, sizeof(border), "%s", s);
            }
            if ((s = json_as_string(json_obj_get(bj, "font"))) != NULL) {
                snprintf(font, sizeof(font), "%s", s);
            }
            const JsonValue *jttl = json_obj_get(bj, "ttl");
            if (jttl) {
                double d = 0.0;
                if (!json_as_double(jttl, &d) || !(d > 0.0) || d > 86400.0) {
                    json_free(bj);
                    send_json(fd, 400, "Bad Request",
                              "{\"error\":\"ttl must be > 0 and <= 86400 seconds\"}", ka);
                    return true;
                }
                ttl_sec = d;
            }
            const JsonValue *jsc = json_obj_get(bj, "scroll");
            if (jsc && json_as_bool(jsc, &scroll_opt)) {
                has_scroll_opt = true;
            }
            const JsonValue *jsp = json_obj_get(bj, "speed");
            if (jsp && !json_as_double(jsp, &speed)) {
                json_free(bj);
                send_json(fd, 400, "Bad Request", "{\"error\":\"speed must be a number\"}", ka);
                return true;
            }
            const JsonValue *jsnd = json_obj_get(bj, "sound");
            if (jsnd && jsnd->type != JSON_NULL) {
                sound_id = parse_alert_json_value(jsnd);
                if (sound_id <= 0) {
                    json_free(bj);
                    send_json(fd, 400, "Bad Request",
                              "{\"error\":\"sound must be 1..3 or ding, chime, bell\"}", ka);
                    return true;
                }
            }
        } else if (!text[0] && req->body && req->body_len > 0 && !bj) {
            /* Plain text notification body */
            const char *s = (const char *)req->body;
            while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
            size_t len = strlen(s);
            while (len > 0 && (s[len - 1] == '\r' || s[len - 1] == '\n')) len--;
            if (len >= sizeof(text)) {
                json_free(bj);
                send_json(fd, 400, "Bad Request", "{\"error\":\"text must be at most 255 bytes\"}", ka);
                return true;
            }
            memcpy(text, s, len);
            text[len] = '\0';
        }
        json_free(bj);

        if (!text[0]) {
            send_json(fd, 400, "Bad Request",
                      "{\"error\":\"provide notification 'text', plain-text body, or a /draw JSON array\"}",
                      ka);
            return true;
        }

        int tw = draw_measure_text(text, font);
        bool do_scroll = has_scroll_opt ? scroll_opt : (tw > disp->width - (border[0] ? 4 : 0));
        int tx = do_scroll ? disp->width : (disp->width - tw) / 2;
        int glyph_h = (strcasecmp(font, "4x6") == 0 || strcasecmp(font, "3x5") == 0 ||
                       strcasecmp(font, "small") == 0) ? 5 :
                      (strcasecmp(font, "8x11") == 0 || strcasecmp(font, "8x8") == 0 ||
                       strcasecmp(font, "large") == 0 || strcasecmp(font, "bold") == 0) ? 9 : 7;
        int ty = (disp->height - glyph_h) / 2;
        if (ty < 0) ty = 0;

        char esc_text[sizeof(text) * 6], esc_color[128], esc_bg[128], esc_border[128], esc_font[64];
        json_escape(text, esc_text, sizeof(esc_text));
        json_escape(color, esc_color, sizeof(esc_color));
        json_escape(bg, esc_bg, sizeof(esc_bg));
        json_escape(border, esc_border, sizeof(esc_border));
        json_escape(font, esc_font, sizeof(esc_font));

        char batch[2400];
        if (border[0]) {
            snprintf(batch, sizeof(batch),
                     "[{\"op\":\"clear\",\"color\":\"%s\"},"
                     "{\"op\":\"rect\",\"x\":0,\"y\":0,\"w\":%d,\"h\":%d,\"color\":\"%s\"},"
                     "{\"op\":\"text\",\"x\":%d,\"y\":%d,\"text\":\"%s\",\"font\":\"%s\","
                     "\"color\":\"%s\",\"scroll\":%s,\"speed\":%.17g}]",
                     esc_bg, disp->width, disp->height, esc_border,
                     tx, ty, esc_text, esc_font, esc_color,
                     do_scroll ? "true" : "false", speed);
        } else {
            snprintf(batch, sizeof(batch),
                     "[{\"op\":\"clear\",\"color\":\"%s\"},"
                     "{\"op\":\"text\",\"x\":%d,\"y\":%d,\"text\":\"%s\",\"font\":\"%s\","
                     "\"color\":\"%s\",\"scroll\":%s,\"speed\":%.17g}]",
                     esc_bg, tx, ty, esc_text, esc_font, esc_color,
                     do_scroll ? "true" : "false", speed);
        }

        int executed = 0;
        char err[256] = {0};
        if (!draw_exec_json_ttl(disp, batch, strlen(batch), ttl_sec,
                                &executed, err, sizeof(err))) {
            send_error(fd, 400, "Bad Request", err[0] ? err : "invalid notification parameters", ka);
            return true;
        }
        if (sound_id > 0) {
            audio_trigger(srv->audio, sound_id, (uint8_t)volume);
        }

        char json[160];
        snprintf(json, sizeof(json), "{\"ok\":true,\"ttl_sec\":%.2f,\"scroll\":%s}",
                 ttl_sec, do_scroll ? "true" : "false");
        send_json(fd, 200, "OK", json, ka);
        return true;
    }

    return false;
}

static bool handle_display_controls(MarkeeServer *srv, int fd, const HttpRequest *req) {
    MarkeeDisplay *disp = srv->disp;
    bool ka = req->keep_alive;

    /* GET /monochrome */
    if (strcmp(req->method, "GET") == 0 &&
        (strcmp(req->path, "/monochrome") == 0 || strcmp(req->path, "/mono") == 0)) {
        bool enabled = false;
        uint8_t mr = 0, mg = 0, mb = 0;
        display_get_monochrome(disp, &enabled, &mr, &mg, &mb);
        char json[128];
        if (enabled) {
            snprintf(json, sizeof(json),
                     "{\"enabled\":true,\"r\":%u,\"g\":%u,\"b\":%u,\"hex\":\"#%02x%02x%02x\"}",
                     mr, mg, mb, mr, mg, mb);
        } else {
            snprintf(json, sizeof(json), "{\"enabled\":false,\"color\":null}");
        }
        send_json(fd, 200, "OK", json, ka);
        return true;
    }

    /* DELETE /monochrome */
    if (strcmp(req->method, "DELETE") == 0 &&
        (strcmp(req->path, "/monochrome") == 0 || strcmp(req->path, "/mono") == 0)) {
        display_set_monochrome(disp, false, 0, 0, 0);
        send_json(fd, 200, "OK", "{\"ok\":true,\"enabled\":false,\"color\":null}", ka);
        return true;
    }

    /* POST or PUT /monochrome (also /mono):
     * Accepts ?color=#rrggbb, JSON {"color":"#rrggbb"} / {"color":null}, or plain body "#rrggbb" / "off" */
    if ((strcmp(req->method, "POST") == 0 || strcmp(req->method, "PUT") == 0) &&
        (strcmp(req->path, "/monochrome") == 0 || strcmp(req->path, "/mono") == 0)) {
        bool disable = false;
        bool has_color = false;
        MarkeeColor mc = {0, 0, 0};
        char val[64];

        if (query_get(req->query, "color", val, sizeof(val))) {
            if (strcasecmp(val, "none") == 0 || strcasecmp(val, "off") == 0 ||
                strcasecmp(val, "false") == 0 || strcasecmp(val, "null") == 0) {
                disable = true;
            } else if (parse_color_param(val, &mc)) {
                has_color = true;
            }
        } else if (query_get(req->query, "enabled", val, sizeof(val)) &&
                   (strcmp(val, "0") == 0 || strcasecmp(val, "false") == 0)) {
            disable = true;
        } else if (req->body && req->body_len > 0) {
            /* Try JSON first, then trimmed plain text color string */
            JsonValue *root = json_parse((const char *)req->body, req->body_len, NULL, 0);
            if (root) {
                if (root->type == JSON_NULL) {
                    disable = true;
                } else if (root->type == JSON_STRING) {
                    const char *s = root->u.sval;
                    if (strcasecmp(s, "none") == 0 || strcasecmp(s, "off") == 0) {
                        disable = true;
                    } else if (draw_parse_color_string(s, &mc)) {
                        has_color = true;
                    }
                } else if (root->type == JSON_OBJECT) {
                    const JsonValue *jen = json_obj_get(root, "enabled");
                    bool en = true;
                    if (jen && json_as_bool(jen, &en) && !en) {
                        disable = true;
                    } else {
                        const JsonValue *jcol = json_obj_get(root, "color");
                        if (jcol) {
                            if (jcol->type == JSON_NULL) {
                                disable = true;
                            } else if (jcol->type == JSON_STRING) {
                                const char *s = jcol->u.sval;
                                if (strcasecmp(s, "none") == 0 || strcasecmp(s, "off") == 0) {
                                    disable = true;
                                } else if (draw_parse_color_string(s, &mc)) {
                                    has_color = true;
                                }
                            }
                        }
                    }
                }
                json_free(root);
            } else {
                const char *s = (const char *)req->body;
                while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
                size_t len = strlen(s);
                while (len > 0 && (s[len - 1] == ' ' || s[len - 1] == '\t' ||
                                   s[len - 1] == '\r' || s[len - 1] == '\n')) {
                    len--;
                }
                if (len > 0 && len < sizeof(val)) {
                    memcpy(val, s, len);
                    val[len] = '\0';
                    if (strcasecmp(val, "none") == 0 || strcasecmp(val, "off") == 0 ||
                        strcasecmp(val, "false") == 0 || strcasecmp(val, "null") == 0) {
                        disable = true;
                    } else if (draw_parse_color_string(val, &mc)) {
                        has_color = true;
                    }
                }
            }
        }

        if (!disable && !has_color) {
            send_json(fd, 400, "Bad Request",
                      "{\"error\":\"provide a 24-bit color (e.g. #00ff00, #ffbf00, amber) or 'off'/'none' to disable\"}",
                      ka);
            return true;
        }

        if (disable) {
            display_set_monochrome(disp, false, 0, 0, 0);
            send_json(fd, 200, "OK", "{\"ok\":true,\"enabled\":false,\"color\":null}", ka);
            return true;
        }

        display_set_monochrome(disp, true, mc.r, mc.g, mc.b);
        char json[128];
        snprintf(json, sizeof(json),
                 "{\"ok\":true,\"enabled\":true,\"r\":%u,\"g\":%u,\"b\":%u,\"hex\":\"#%02x%02x%02x\"}",
                 mc.r, mc.g, mc.b, mc.r, mc.g, mc.b);
        send_json(fd, 200, "OK", json, ka);
        return true;
    }

    /* GET /brightness */
    if (strcmp(req->method, "GET") == 0 && strcmp(req->path, "/brightness") == 0) {
        char json[64];
        snprintf(json, sizeof(json), "{\"brightness\":%u}",
                 (unsigned)display_get_brightness(disp));
        send_json(fd, 200, "OK", json, ka);
        return true;
    }

    /* POST or PUT /brightness */
    if ((strcmp(req->method, "POST") == 0 || strcmp(req->method, "PUT") == 0) &&
        strcmp(req->path, "/brightness") == 0) {
        char val[32];
        int b = -1;
        bool ok = false;
        if (query_get(req->query, "value", val, sizeof(val)) && parse_int_param(val, &b)) {
            ok = true;
        } else if (req->body && req->body_len > 0) {
            /* JSON object {"brightness":N} / {"value":N}, or a bare number such as "75" */
            JsonValue *bj = parse_body_json(req->body, req->body_len);
            if (bj && bj->type == JSON_OBJECT) {
                ok = json_member_int(bj, "brightness", &b) || json_member_int(bj, "value", &b);
            } else if (bj && bj->type == JSON_NUMBER) {
                double d = bj->u.nval;
                if (d == (double)(long)d && d >= -1000.0 && d <= 1000.0) {
                    b = (int)d;
                    ok = true;
                }
            }
            json_free(bj);
        }
        if (!ok || b < 0 || b > 100) {
            send_json(fd, 400, "Bad Request",
                      "{\"error\":\"brightness must be an integer 0..100\"}", ka);
            return true;
        }
        display_set_brightness(disp, (uint8_t)b);
        char json[64];
        snprintf(json, sizeof(json), "{\"ok\":true,\"brightness\":%d}", b);
        send_json(fd, 200, "OK", json, ka);
        return true;
    }

    /* GET /idle */
    if (strcmp(req->method, "GET") == 0 && strcmp(req->path, "/idle") == 0) {
        double timeout = 0.0;
        uint8_t ib = 20;
        bool dimmed = false;
        display_get_idle_dim(disp, &timeout, &ib, &dimmed);
        char json[160];
        snprintf(json, sizeof(json),
                 "{\"enabled\":%s,\"timeout_sec\":%.2f,\"brightness\":%u,\"dimmed\":%s}",
                 timeout > 0.0 ? "true" : "false", timeout, (unsigned)ib,
                 dimmed ? "true" : "false");
        send_json(fd, 200, "OK", json, ka);
        return true;
    }

    /* DELETE /idle */
    if (strcmp(req->method, "DELETE") == 0 && strcmp(req->path, "/idle") == 0) {
        double timeout = 0.0;
        uint8_t ib = 20;
        display_get_idle_dim(disp, &timeout, &ib, NULL);
        display_set_idle_dim(disp, 0.0, ib);
        send_json(fd, 200, "OK", "{\"ok\":true,\"enabled\":false,\"timeout_sec\":0}", ka);
        return true;
    }

    /* POST or PUT /idle */
    if ((strcmp(req->method, "POST") == 0 || strcmp(req->method, "PUT") == 0) &&
        strcmp(req->path, "/idle") == 0) {
        double timeout = 0.0;
        uint8_t ib_cur = 20;
        display_get_idle_dim(disp, &timeout, &ib_cur, NULL);
        int ib = (int)ib_cur;
        bool got_any = false;
        bool valid = true;

        char val[32];
        if (query_get(req->query, "timeout", val, sizeof(val)) ||
            query_get(req->query, "timeout_sec", val, sizeof(val))) {
            char *end = NULL;
            double d = strtod(val, &end);
            if (end == val || *end != '\0' || !(d >= 0.0 && d <= 86400.0)) {
                valid = false;
            } else {
                timeout = d;
                got_any = true;
            }
        }
        if (valid && query_get(req->query, "brightness", val, sizeof(val))) {
            if (!parse_int_param(val, &ib) || ib < 0 || ib > 100) {
                valid = false;
            } else {
                got_any = true;
            }
        }
        if (valid && !got_any && req->body && req->body_len > 0) {
            JsonValue *bj = parse_body_json(req->body, req->body_len);
            if (bj && bj->type == JSON_OBJECT) {
                const JsonValue *jt = json_obj_get(bj, "timeout_sec");
                if (!jt) jt = json_obj_get(bj, "timeout");
                if (jt) {
                    double d = -1.0;
                    if (!json_as_double(jt, &d) || d < 0.0 || d > 86400.0) valid = false;
                    else { timeout = d; got_any = true; }
                }
                const JsonValue *jb = json_obj_get(bj, "brightness");
                if (valid && jb) {
                    if (!json_member_int(bj, "brightness", &ib) || ib < 0 || ib > 100) valid = false;
                    else got_any = true;
                }
            } else {
                valid = false;
            }
            json_free(bj);
        }

        if (!valid || !got_any) {
            send_json(fd, 400, "Bad Request",
                      "{\"error\":\"provide timeout (0..86400 sec) and/or brightness (0..100)\"}",
                      ka);
            return true;
        }

        display_set_idle_dim(disp, timeout, (uint8_t)ib);
        char json[160];
        snprintf(json, sizeof(json),
                 "{\"ok\":true,\"enabled\":%s,\"timeout_sec\":%.2f,\"brightness\":%d}",
                 timeout > 0.0 ? "true" : "false", timeout, ib);
        send_json(fd, 200, "OK", json, ka);
        return true;
    }

    /* POST /demo */
    if (strcmp(req->method, "POST") == 0 && strcmp(req->path, "/demo") == 0) {
        char val[16];
        bool enabled = true;
        if (query_get(req->query, "enabled", val, sizeof(val))) {
            enabled = !(strcmp(val, "0") == 0 || strcasecmp(val, "false") == 0);
        }
        display_set_demo(disp, enabled);
        char json[64];
        snprintf(json, sizeof(json), "{\"ok\":true,\"demo_active\":%s}",
                 enabled ? "true" : "false");
        send_json(fd, 200, "OK", json, ka);
        return true;
    }

    /* GET /run: the running program and the ones available (built-ins + user Lua scripts) */
    if (strcmp(req->method, "GET") == 0 && strcmp(req->path, "/run") == 0) {
        char running[64];
        bool has_running = programs_get_running_name(disp, running, sizeof(running));
        char json[2048];
        int n = snprintf(json, sizeof(json), "{\"running\":%s%s%s,\"apps\":[",
                         has_running ? "\"" : "", has_running ? running : "null",
                         has_running ? "\"" : "");
        for (int i = 0; i < MARKEE_PROG_COUNT && n > 0 && (size_t)n < sizeof(json); i++) {
            n += snprintf(json + n, sizeof(json) - (size_t)n, "%s\"%s\"", i ? "," : "", programs_name(i));
        }
        if (n > 0 && (size_t)n < sizeof(json)) {
            n += snprintf(json + n, sizeof(json) - (size_t)n, "],\"scripts\":[");
        }
        MarkeeUserScript scripts[32];
        size_t sc = programs_list_user_scripts(scripts, 32);
        for (size_t i = 0; i < sc && n > 0 && (size_t)n < sizeof(json); i++) {
            n += snprintf(json + n, sizeof(json) - (size_t)n, "%s\"%s\"", i ? "," : "", scripts[i].name);
        }
        if (n > 0 && (size_t)n < sizeof(json)) snprintf(json + n, sizeof(json) - (size_t)n, "]}");
        send_json(fd, 200, "OK", json, ka);
        return true;
    }

    /* POST /run?app=<builtin|script>[&city=...][&units=c|f][&24h=1][&lat=...&lon=...] */
    if (strcmp(req->method, "POST") == 0 && strcmp(req->path, "/run") == 0) {
        char app_name[128];
        if (!query_get(req->query, "app", app_name, sizeof(app_name)) || !app_name[0]) {
            send_error(fd, 400, "Bad Request",
                       "'app' must be one of: demo, clock, weather, life, shapes, jump, pomodoro, sky (or a script in ~/.config/markee/scripts)",
                       ka);
            return true;
        }
        char val[sizeof(req->query)];  /* a decoded value is never longer than the query */
        MarkeeProgramOptions opts;
        programs_get_defaults(&opts);
        if (query_get(req->query, "city", val, sizeof(val))) {
            size_t len = strlen(val);
            bool ok = len < sizeof(opts.weather_city);
            for (size_t i = 0; ok && i < len; i++) ok = (unsigned char)val[i] >= 0x20 && val[i] != 0x7f;
            if (!ok) {
                send_error(fd, 400, "Bad Request", "'city' must be at most 95 printable characters", ka);
                return true;
            }
            memcpy(opts.weather_city, val, len + 1);
        }
        if (query_get(req->query, "units", val, sizeof(val))) {
            if (strcasecmp(val, "c") == 0 || strcasecmp(val, "celsius") == 0) opts.weather_fahrenheit = false;
            else if (strcasecmp(val, "f") == 0 || strcasecmp(val, "fahrenheit") == 0) opts.weather_fahrenheit = true;
            else {
                send_error(fd, 400, "Bad Request", "'units' must be c or f", ka);
                return true;
            }
        }
        if (query_get(req->query, "24h", val, sizeof(val))) {
            if (strcmp(val, "1") == 0 || strcasecmp(val, "true") == 0) opts.clock_24h = true;
            else if (strcmp(val, "0") == 0 || strcasecmp(val, "false") == 0) opts.clock_24h = false;
            else {
                send_error(fd, 400, "Bad Request", "'24h' must be 1, 0, true or false", ka);
                return true;
            }
        }
        bool has_lat = query_get(req->query, "lat", val, sizeof(val));
        double lat_v = 0.0, lon_v = 0.0;
        if (has_lat) {
            char *end = NULL;
            lat_v = strtod(val, &end);
            if (!end || *end != '\0' || !isfinite(lat_v) || lat_v < -90.0 || lat_v > 90.0) {
                send_error(fd, 400, "Bad Request", "'lat' must be a number in -90..90", ka);
                return true;
            }
        }
        bool has_lon = query_get(req->query, "lon", val, sizeof(val));
        if (has_lon) {
            char *end = NULL;
            lon_v = strtod(val, &end);
            if (!end || *end != '\0' || !isfinite(lon_v) || lon_v < -180.0 || lon_v > 180.0) {
                send_error(fd, 400, "Bad Request", "'lon' must be a number in -180..180", ka);
                return true;
            }
        }
        if (has_lat != has_lon) {
            send_error(fd, 400, "Bad Request", "provide both 'lat' and 'lon'", ka);
            return true;
        }
        if (has_lat && has_lon) {
            opts.sky_lat = lat_v;
            opts.sky_lon = lon_v;
            opts.has_sky_coords = true;
        }
        /* Allow --repo / ?repo= to configure pr_repo when running pr_watch. */
        bool is_pr_watch = strcasecmp(app_name, "pr_watch") == 0;
        const struct { const char *qkey; char *dst; size_t cap; } str_params[] = {
            {"targets", opts.uptime_targets, sizeof(opts.uptime_targets)},
            {"ics",     opts.meeting_ics,    sizeof(opts.meeting_ics)},
            {"repo",    is_pr_watch ? opts.pr_repo : opts.git_repo,
                        is_pr_watch ? sizeof(opts.pr_repo) : sizeof(opts.git_repo)},
            {"github",  opts.git_github,     sizeof(opts.git_github)},
            {"pr",      opts.pr_number,      sizeof(opts.pr_number)},
            {"path",    opts.log_path,       sizeof(opts.log_path)},
            {"match",   opts.log_match,      sizeof(opts.log_match)},
        };
        for (size_t i = 0; i < sizeof(str_params) / sizeof(str_params[0]); i++) {
            if (query_get(req->query, str_params[i].qkey, val, sizeof(val))) {
                size_t len = strlen(val);
                bool ok = len < str_params[i].cap;
                for (size_t j = 0; ok && j < len; j++) ok = (unsigned char)val[j] >= 0x20 && val[j] != 0x7f;
                if (!ok) {
                    char msg[128];
                    snprintf(msg, sizeof(msg), "'%s' must be printable and at most %zu chars",
                             str_params[i].qkey, str_params[i].cap - 1);
                    send_error(fd, 400, "Bad Request", msg, ka);
                    return true;
                }
                memcpy(str_params[i].dst, val, len + 1);
            }
        }
        char err[160] = {0};
        if (!programs_run_name(disp, app_name, &opts, err, sizeof(err))) {
            send_error(fd, 400, "Bad Request", err[0] ? err : "unknown app", ka);
            return true;
        }
        char running[sizeof(app_name)];
        if (!programs_get_running_name(disp, running, sizeof(running))) {
            snprintf(running, sizeof(running), "%s", app_name);
        }
        char json[192];
        snprintf(json, sizeof(json), "{\"ok\":true,\"running\":\"%s\"}", running);
        send_json(fd, 200, "OK", json, ka);
        return true;
    }

    return false;
}

static bool handle_alert(MarkeeServer *srv, int fd, const HttpRequest *req) {
    bool ka = req->keep_alive;

    /* GET /alert, /alerts, /api/alert, /api/alerts */
    if (strcmp(req->method, "GET") == 0 &&
        (strcmp(req->path, "/alert") == 0 || strcmp(req->path, "/alerts") == 0 ||
         strcmp(req->path, "/api/alert") == 0 || strcmp(req->path, "/api/alerts") == 0)) {
        char json[1024];
        int off = snprintf(json, sizeof(json),
                           "{\"audio_ready\":%s,\"alerts_played\":%llu,\"sounds\":[",
                           audio_is_ready(srv->audio) ? "true" : "false",
                           (unsigned long long)audio_get_trigger_count(srv->audio));
        for (int i = 1; i <= MARKEE_ALERT_COUNT && off > 0 && (size_t)off < sizeof(json); i++) {
            const MarkeeAlertInfo *info = audio_get_alert_info(i);
            off += snprintf(json + off, sizeof(json) - (size_t)off,
                            "%s{\"id\":%d,\"name\":\"%s\",\"description\":\"%s\",\"duration_ms\":%d}",
                            i > 1 ? "," : "",
                            info->id, info->name, info->description, info->duration_ms);
        }
        if (off > 0 && (size_t)off + 3 < sizeof(json)) {
            snprintf(json + off, sizeof(json) - (size_t)off, "]}");
        }
        send_json(fd, 200, "OK", json, ka);
        return true;
    }

    /* POST /alert/<id|name> or POST /api/alert/<id|name> */
    if (strcmp(req->method, "POST") == 0) {
        const char *seg = alert_path_segment(req->path);
        if (seg) {
            int sound_id = audio_parse_alert_id(seg);
            const char *sys_snd = (sound_id <= 0) ? audio_parse_system_sound(seg) : NULL;
            if (sound_id <= 0 && !sys_snd) {
                char msg[256];
                snprintf(msg, sizeof(msg),
                         "unknown alert sound '%s' (valid: 1/ding, 2/chime, 3/bell, or macOS system sound)", seg);
                send_error(fd, 404, "Not Found", msg, ka);
                return true;
            }
            JsonValue *bj = NULL;
            if (req->body && req->body_len > 0) {
                const char *s = (const char *)req->body;
                while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
                if (*s != '\0') {
                    bj = parse_body_json(req->body, req->body_len);
                    if (!bj || bj->type != JSON_OBJECT) {
                        json_free(bj);
                        send_json(fd, 400, "Bad Request",
                                  "{\"error\":\"optional body must be a JSON object (e.g. {\\\"volume\\\":80})\"}",
                                  ka);
                        return true;
                    }
                }
            }
            int volume = 100;
            bool vol_ok = extract_alert_volume(req, bj, &volume);
            json_free(bj);
            if (!vol_ok) {
                send_json(fd, 400, "Bad Request",
                          "{\"error\":\"volume must be an integer 0..100\"}", ka);
                return true;
            }
            char json[160];
            if (sys_snd) {
                bool played = false;
                (void)audio_trigger_system(srv->audio, sys_snd, (uint8_t)volume, &played);
                snprintf(json, sizeof(json),
                         "{\"ok\":true,\"system_sound\":\"%s\",\"volume\":%d,\"played\":%s}",
                         sys_snd, volume, played ? "true" : "false");
            } else {
                const MarkeeAlertInfo *info = audio_get_alert_info(sound_id);
                bool played = audio_trigger(srv->audio, sound_id, (uint8_t)volume);
                snprintf(json, sizeof(json),
                         "{\"ok\":true,\"id\":%d,\"name\":\"%s\",\"volume\":%d,\"played\":%s}",
                         info->id, info->name, volume, played ? "true" : "false");
            }
            send_json(fd, 200, "OK", json, ka);
            return true;
        }
    }

    /* POST /alert or POST /api/alert */
    if (strcmp(req->method, "POST") == 0 &&
        (strcmp(req->path, "/alert") == 0 || strcmp(req->path, "/api/alert") == 0)) {
        int sound_id = 1; /* default: 1 (ding) */
        bool sound_ok = true;
        char val[64];

        JsonValue *bj = parse_body_json(req->body, req->body_len);
        int volume = 100;
        if (!extract_alert_volume(req, bj, &volume)) {
            json_free(bj);
            send_json(fd, 400, "Bad Request",
                      "{\"error\":\"volume must be an integer 0..100\"}", ka);
            return true;
        }

        /* Optional custom melody sequence: ?melody=C5:120,E5:120,G5:240 or JSON {"melody":"..."} */
        char melody[256] = {0};
        if (query_get(req->query, "melody", melody, sizeof(melody)) ||
            (bj && bj->type == JSON_OBJECT &&
             json_as_string(json_obj_get(bj, "melody")) != NULL)) {
            if (!melody[0] && bj) {
                snprintf(melody, sizeof(melody), "%s", json_as_string(json_obj_get(bj, "melody")));
            }
            json_free(bj);
            bool played = false;
            if (!audio_trigger_melody(srv->audio, melody, (uint8_t)volume, &played)) {
                send_json(fd, 400, "Bad Request",
                          "{\"error\":\"invalid melody syntax (e.g. C5:120,E5:120,G5:240; R for rest)\"}",
                          ka);
                return true;
            }
            char esc[320], json[448];
            json_escape(melody, esc, sizeof(esc));
            snprintf(json, sizeof(json),
                     "{\"ok\":true,\"melody\":\"%s\",\"volume\":%d,\"played\":%s}",
                     esc, volume, played ? "true" : "false");
            send_json(fd, 200, "OK", json, ka);
            return true;
        }

        const char *sys_snd = NULL;
        if (query_get(req->query, "sound", val, sizeof(val)) ||
            query_get(req->query, "id", val, sizeof(val))) {
            sound_id = audio_parse_alert_id(val);
            if (sound_id <= 0) sys_snd = audio_parse_system_sound(val);
            sound_ok = (sound_id > 0 || sys_snd != NULL);
        } else if (req->body && req->body_len > 0) {
            const char *s = (const char *)req->body;
            while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
            if (*s != '\0') {
                if (bj) {
                    if (bj->type == JSON_OBJECT) {
                        const JsonValue *js = json_obj_get(bj, "sound");
                        if (!js) js = json_obj_get(bj, "id");
                        if (js) {
                            sound_id = parse_alert_json_value(js);
                            if (sound_id <= 0 && js->type == JSON_STRING) {
                                sys_snd = audio_parse_system_sound(js->u.sval);
                            }
                            sound_ok = (sound_id > 0 || sys_snd != NULL);
                        }
                    } else if (bj->type == JSON_NUMBER || bj->type == JSON_STRING) {
                        sound_id = parse_alert_json_value(bj);
                        if (sound_id <= 0 && bj->type == JSON_STRING) {
                            sys_snd = audio_parse_system_sound(bj->u.sval);
                        }
                        sound_ok = (sound_id > 0 || sys_snd != NULL);
                    } else {
                        sound_ok = false;
                    }
                } else {
                    sound_id = audio_parse_alert_id(s);
                    if (sound_id <= 0) sys_snd = audio_parse_system_sound(s);
                    sound_ok = (sound_id > 0 || sys_snd != NULL);
                }
            }
        }
        json_free(bj);

        if (!sound_ok) {
            send_json(fd, 400, "Bad Request",
                      "{\"error\":\"sound must be 1..3, ding/chime/bell, or a macOS system sound\"}", ka);
            return true;
        }

        char json[160];
        if (sys_snd) {
            bool played = false;
            (void)audio_trigger_system(srv->audio, sys_snd, (uint8_t)volume, &played);
            snprintf(json, sizeof(json),
                     "{\"ok\":true,\"system_sound\":\"%s\",\"volume\":%d,\"played\":%s}",
                     sys_snd, volume, played ? "true" : "false");
        } else {
            const MarkeeAlertInfo *info = audio_get_alert_info(sound_id);
            bool played = audio_trigger(srv->audio, sound_id, (uint8_t)volume);
            snprintf(json, sizeof(json),
                     "{\"ok\":true,\"id\":%d,\"name\":\"%s\",\"volume\":%d,\"played\":%s}",
                     info->id, info->name, volume, played ? "true" : "false");
        }
        send_json(fd, 200, "OK", json, ka);
        return true;
    }

    return false;
}

static bool handle_events(MarkeeServer *srv, int fd, const HttpRequest *req) {
    MarkeeDisplay *disp = srv->disp;
    bool ka = req->keep_alive;

    /* GET /events or /api/events (JSON polling, long-poll ?wait=ms, or SSE ?stream=1 / Accept: text/event-stream) */
    if (strcmp(req->method, "GET") == 0 &&
        (strcmp(req->path, "/events") == 0 || strcmp(req->path, "/api/events") == 0)) {
        uint64_t since_id = 0;
        char val[32];
        if (query_get(req->query, "since", val, sizeof(val))) {
            char *end = NULL;
            unsigned long long v = strtoull(val, &end, 10);
            if (end == val || *end != '\0') {
                send_json(fd, 400, "Bad Request",
                          "{\"error\":\"since must be a non-negative integer\"}", ka);
                return true;
            }
            since_id = (uint64_t)v;
        }

        if (is_sse_request(req)) {
            int max_events = 0; /* 0 = unlimited */
            if (query_get(req->query, "max", val, sizeof(val))) {
                if (!parse_int_param(val, &max_events) || max_events < 0) {
                    send_json(fd, 400, "Bad Request",
                              "{\"error\":\"max must be a non-negative integer\"}", ka);
                    return true;
                }
            }
            const char *sse_hdr =
                "HTTP/1.1 200 OK\r\n"
                "Content-Type: text/event-stream\r\n"
                "Cache-Control: no-cache\r\n"
                "Access-Control-Allow-Origin: *\r\n"
                "Connection: close\r\n"
                "\r\n";
            if (!send_all(fd, sse_hdr, strlen(sse_hdr))) return true;

            int sent = 0;
            while (atomic_load(&srv->running)) {
                MarkeeEvent evs[16];
                size_t n = display_wait_for_events(disp, since_id, 500, evs, 16);
                if (!atomic_load(&srv->running)) break;
                if (n == 0) {
                    const char *ping = ": keepalive\n\n";
                    if (!send_all(fd, ping, strlen(ping))) break;
                    continue;
                }
                for (size_t i = 0; i < n; i++) {
                    char ev_json[256];
                    char chunk[384];
                    format_event_json(&evs[i], ev_json, sizeof(ev_json));
                    int clen = snprintf(chunk, sizeof(chunk),
                                        "id: %llu\nevent: %s\ndata: %s\n\n",
                                        (unsigned long long)evs[i].id,
                                        display_event_type_name(evs[i].type),
                                        ev_json);
                    if (clen <= 0 || !send_all(fd, chunk, (size_t)clen)) return true;
                    since_id = evs[i].id;
                    sent++;
                    if (max_events > 0 && sent >= max_events) return true;
                }
            }
            return true;
        }

        int wait_ms = 0;
        if (query_get(req->query, "wait", val, sizeof(val))) {
            if (!parse_int_param(val, &wait_ms) || wait_ms < 0 || wait_ms > 5000) {
                send_json(fd, 400, "Bad Request",
                          "{\"error\":\"wait must be an integer 0..5000 (ms)\"}", ka);
                return true;
            }
        }

        MarkeeEvent evs[MARKEE_EVENT_RING_CAP];
        size_t n = (wait_ms > 0)
                       ? display_wait_for_events(disp, since_id, wait_ms, evs, MARKEE_EVENT_RING_CAP)
                       : display_get_events_since(disp, since_id, evs, MARKEE_EVENT_RING_CAP);
        uint64_t last_id = display_get_last_event_id(disp);

        size_t cap = 128 + n * 256;
        char *buf = malloc(cap);
        if (!buf) {
            send_json(fd, 500, "Internal Server Error", "{\"error\":\"out of memory\"}", ka);
            return true;
        }
        size_t off = (size_t)snprintf(buf, cap, "{\"last_id\":%llu,\"events\":[",
                                      (unsigned long long)last_id);
        for (size_t i = 0; i < n; i++) {
            char ev_json[256];
            int elen = format_event_json(&evs[i], ev_json, sizeof(ev_json));
            if (elen > 0) {
                size_t ulen = (size_t)elen;
                if (ulen >= sizeof(ev_json)) ulen = sizeof(ev_json) - 1;
                if (off + ulen + 8 < cap) {
                    if (i > 0) buf[off++] = ',';
                    memcpy(buf + off, ev_json, ulen);
                    off += ulen;
                }
            }
        }
        if (off + 3 < cap) {
            buf[off++] = ']';
            buf[off++] = '}';
            buf[off] = '\0';
        }
        send_json(fd, 200, "OK", buf, ka);
        free(buf);
        return true;
    }

    /* POST /events or /api/events: inject a button/click event (useful for automation & headless tests) */
    if (strcmp(req->method, "POST") == 0 &&
        (strcmp(req->path, "/events") == 0 || strcmp(req->path, "/api/events") == 0)) {
        MarkeeEventType etype = MARKEE_EVT_BUTTON;
        int ex = -1, ey = -1;
        char detail[32] = "action";

        JsonValue *bj = parse_body_json(req->body, req->body_len);
        if (bj && bj->type == JSON_OBJECT) {
            const char *ts = json_as_string(json_obj_get(bj, "type"));
            if (ts && strcasecmp(ts, "click") == 0) {
                etype = MARKEE_EVT_CLICK;
                snprintf(detail, sizeof(detail), "left");
            }
            json_member_int(bj, "x", &ex);
            json_member_int(bj, "y", &ey);
            const char *ds = json_as_string(json_obj_get(bj, "detail"));
            if (ds && *ds) snprintf(detail, sizeof(detail), "%s", ds);
        }
        json_free(bj);

        display_push_event(disp, etype, ex, ey, detail);
        char json[128];
        snprintf(json, sizeof(json), "{\"ok\":true,\"id\":%llu}",
                 (unsigned long long)display_get_last_event_id(disp));
        send_json(fd, 200, "OK", json, ka);
        return true;
    }

    return false;
}

static bool handle_record(MarkeeServer *srv, int fd, const HttpRequest *req) {
    MarkeeDisplay *disp = srv->disp;
    bool ka = req->keep_alive;

    /* GET /record or /api/record */
    if (strcmp(req->method, "GET") == 0 &&
        (strcmp(req->path, "/record") == 0 || strcmp(req->path, "/api/record") == 0)) {
        bool active = false;
        size_t frames = 0, max_f = 0;
        int fps = 0;
        display_get_record_status(disp, &active, &frames, &fps, &max_f);
        char json[160];
        snprintf(json, sizeof(json),
                 "{\"recording\":%s,\"frames\":%zu,\"fps\":%d,\"max_frames\":%zu}",
                 active ? "true" : "false", frames, fps, max_f);
        send_json(fd, 200, "OK", json, ka);
        return true;
    }

    /* POST /record or /api/record: start capturing frames into an animated GIF */
    if (strcmp(req->method, "POST") == 0 &&
        (strcmp(req->path, "/record") == 0 || strcmp(req->path, "/api/record") == 0)) {
        int fps = 15;
        int max_f = 300;
        char val[32];
        if (query_get(req->query, "fps", val, sizeof(val))) {
            if (!parse_int_param(val, &fps) || fps < 2 || fps > 30) {
                send_json(fd, 400, "Bad Request",
                          "{\"error\":\"fps must be an integer 2..30\"}", ka);
                return true;
            }
        }
        if (query_get(req->query, "max_frames", val, sizeof(val))) {
            if (!parse_int_param(val, &max_f) || max_f < 1 || max_f > 1200) {
                send_json(fd, 400, "Bad Request",
                          "{\"error\":\"max_frames must be an integer 1..1200\"}", ka);
                return true;
            }
        }
        display_record_start(disp, fps, (size_t)max_f);
        char json[128];
        snprintf(json, sizeof(json),
                 "{\"ok\":true,\"recording\":true,\"fps\":%d,\"max_frames\":%d}",
                 fps, max_f);
        send_json(fd, 200, "OK", json, ka);
        return true;
    }

    /* DELETE /record or /api/record: stop recording and return animated image/gif */
    if (strcmp(req->method, "DELETE") == 0 &&
        (strcmp(req->path, "/record") == 0 || strcmp(req->path, "/api/record") == 0)) {
        uint8_t *gif = NULL;
        size_t gif_len = 0;
        if (!display_record_stop(disp, &gif, &gif_len)) {
            send_json(fd, 400, "Bad Request",
                      "{\"error\":\"no recorded frames available (call POST /record first)\"}",
                      ka);
            return true;
        }
        send_response(fd, 200, "OK", "image/gif", gif, gif_len, ka);
        free(gif);
        return true;
    }

    return false;
}

static void send_error_json(int fd, int code, const char *reason, const char *msg, bool ka) {
    char esc[600], json[700];
    json_escape(msg, esc, sizeof(esc));
    snprintf(json, sizeof(json), "{\"error\":\"%s\"}", esc);
    send_json(fd, code, reason, json, ka);
}

#define DEBUG_TICK_MAX_MS 3600000 /* one hour per tick */

/* POST /debug/tick?ms=N: advance the --fake-time clock, then wait for the main loop to tick. */
static bool handle_debug_tick(MarkeeServer *srv, int fd, const HttpRequest *req) {
    if (strcmp(req->path, "/debug/tick") != 0 && strcmp(req->path, "/api/debug/tick") != 0) return false;
    if (strcmp(req->method, "POST") != 0) return false;  /* 405 via route_allow */
    MarkeeDisplay *disp = srv->disp;
    bool ka = req->keep_alive;

    char val[16];
    int ms = 0;
    if (!query_get(req->query, "ms", val, sizeof(val)) || !parse_int_param(val, &ms) ||
        ms < 0 || ms > DEBUG_TICK_MAX_MS) {
        send_error_json(fd, 400, "Bad Request", "ms must be an integer from 0 to 3600000", ka);
        return true;
    }
    double now = 0.0;
    if (!display_advance_fake_time(disp, (double)ms / 1000.0, &now)) {
        send_error_json(fd, 409, "Conflict", "start markee with --fake-time to use /debug/tick", ka);
        return true;
    }
    programs_notify_tick();
    /* Answer once animations reflect the new time, so a following GET /frame sees them. */
    bool ticked = display_wait_tick(disp, now, 1.0);
    char json[128];
    snprintf(json, sizeof(json), "{\"ok\":true,\"ms\":%d,\"now_ms\":%.0f,\"ticked\":%s}",
             ms, now * 1000.0, ticked ? "true" : "false");
    send_json(fd, 200, "OK", json, ka);
    return true;
}

/* POST /window/raise and POST /url: actions that run on the main (window) thread. */
static bool handle_app_actions(MarkeeServer *srv, int fd, const HttpRequest *req) {
    bool ka = req->keep_alive;
    bool is_raise = strcmp(req->path, "/window/raise") == 0;
    bool is_url = strcmp(req->path, "/url") == 0;
    if (!is_raise && !is_url) return false;
    if (strcmp(req->method, "POST") != 0) return false;  /* 405 via route_allow */
    if (!srv->appq) {
        send_error_json(fd, 503, "Service Unavailable", "no window to run this action", ka);
        return true;
    }

    AppqAction a = {.kind = APPQ_RAISE};
    char *url = NULL;
    if (is_url) {
        /* The URL comes as the request body (text/plain), or as ?url= for short links. */
        size_t n = 0;
        if (req->body && req->body_len > 0) {
            n = req->body_len;
            if (n > MARKEE_MAX_URL_LEN) {
                send_error_json(fd, 413, "Payload Too Large", "URL too long", ka);
                return true;
            }
            url = malloc(n + 1);
            if (url) {
                memcpy(url, req->body, n);
                url[n] = '\0';
                while (n > 0 && (url[n - 1] == '\n' || url[n - 1] == '\r' || url[n - 1] == ' ')) url[--n] = '\0';
            }
        } else {
            url = malloc(512);
            if (url && query_get(req->query, "url", url, 512)) n = strlen(url);
        }
        if (!url) {
            send_error_json(fd, 500, "Internal Server Error", "out of memory", ka);
            return true;
        }
        if (n == 0 || strncasecmp(url, "markee:", 7) != 0) {
            free(url);
            send_error_json(fd, 400, "Bad Request", "expected a markee:// URL as the body or ?url=", ka);
            return true;
        }
        a.kind = APPQ_URL;
        a.str = url;
    }

    char err[256] = {0};
    bool ok = appq_call(srv->appq, &a, 2000, err, sizeof(err));
    free(url);
    if (!ok) {
        bool busy = strstr(err, "timed out") || strstr(err, "shutting down") || strstr(err, "pending");
        if (busy) send_error_json(fd, 503, "Service Unavailable", err, ka);
        else send_error_json(fd, 400, "Bad Request", err[0] ? err : "invalid URL", ka);
        return true;
    }
    send_json(fd, 200, "OK", "{\"ok\":true}", ka);
    return true;
}

static void handle_request(MarkeeServer *srv, int fd, const HttpRequest *req, bool trusted) {
    bool ka = req->keep_alive;
    markee_log_debug("http", "%s %s (local=%d body=%zu)",
                     req->method, req->path, trusted ? 1 : 0, req->body_len);


    if (strcmp(req->method, "OPTIONS") == 0) {
        send_response(fd, 204, "No Content", "text/plain", "", 0, ka);
        return;
    }

    if (trusted) {
        /* Local control socket: the 0600 socket file is the access check. */
    } else if (!origin_allowed(srv, req)) {
        const char *body = "{\"error\":\"cross-origin request refused; start markee with --token to allow other origins\"}";
        send_response(fd, 403, "Forbidden", "application/json", body, strlen(body), ka);
        return;
    } else if (!request_authorized(srv, req)) {
        const char *body = "{\"error\":\"unauthorized; provide Authorization: Bearer <token> or ?token=\"}";
        send_response_ex(fd, 401, "Unauthorized", "application/json",
                         body, strlen(body), ka, "WWW-Authenticate: Bearer\r\n");
        return;
    }

    if (handle_info_and_ui(srv, fd, req)) return;
    if (handle_frame_io(srv, fd, req)) return;
    if (handle_animate(srv, fd, req)) return;
    if (handle_pixel_ops(srv, fd, req)) return;
    if (handle_draw_and_notify(srv, fd, req)) return;
    if (handle_display_controls(srv, fd, req)) return;
    if (handle_alert(srv, fd, req)) return;
    if (handle_events(srv, fd, req)) return;
    if (handle_record(srv, fd, req)) return;
    if (handle_app_actions(srv, fd, req)) return;
    if (handle_debug_tick(srv, fd, req)) return;

    const char *allow = route_allow(req->path);
    if (allow) {
        char hdr[128];
        char body[192];
        snprintf(hdr, sizeof(hdr), "Allow: %s\r\n", allow);
        /* Method came from the client: escape it rather than embedding raw. */
        char esc_method[64];
        json_escape(req->method, esc_method, sizeof(esc_method));
        snprintf(body, sizeof(body), "{\"error\":\"method %s not allowed; allowed: %s\"}",
                 esc_method, allow);
        send_response_ex(fd, 405, "Method Not Allowed", "application/json",
                         body, strlen(body), ka, hdr);
        return;
    }
    send_json(fd, 404, "Not Found", "{\"error\":\"endpoint not found\"}", ka);
}

static void *client_thread_main(void *arg) {
    ClientCtx *ctx = (ClientCtx *)arg;
    MarkeeServer *srv = ctx->srv;
    int fd = ctx->client_fd;
    int slot = ctx->slot;
    bool trusted = ctx->trusted;
    free(ctx);

    struct timeval tv = {.tv_sec = 5, .tv_usec = 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    int nodelay = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));

    SockReader reader;
    reader.fd = fd;
    reader.len = 0;
    reader.pos = 0;
    reader.overflow = false;

    while (atomic_load(&srv->running)) {
        HttpRequest req;
        int rc = read_http_request(&reader, &req);
        if (rc == READ_EOF) {
            free(req.body);
            break;
        }
        if (rc == READ_URI_TOO_LONG) {
            send_json(fd, 414, "URI Too Long",
                      "{\"error\":\"request target too long (max 255-byte path, 511-byte query)\"}",
                      false);
            free(req.body);
            break;
        }
        if (rc == READ_TOO_LARGE) {
            send_json(fd, 413, "Payload Too Large",
                      "{\"error\":\"request body exceeds 1 MiB\"}", false);
            free(req.body);
            break;
        }
        if (rc != READ_OK) {
            send_json(fd, 400, "Bad Request", "{\"error\":\"malformed HTTP request\"}", false);
            free(req.body);
            break;
        }

        handle_request(srv, fd, &req, trusted);
        bool sse_close = (strcmp(req.method, "GET") == 0 &&
                          (strcmp(req.path, "/events") == 0 || strcmp(req.path, "/api/events") == 0) &&
                          is_sse_request(&req));
        free(req.body);

        if (!req.keep_alive || sse_close) {
            break;
        }
    }

    pthread_mutex_lock(&srv->clients_lock);
    if (slot >= 0 && slot < MARKEE_MAX_CLIENTS && srv->client_fds[slot] == fd) {
        srv->client_fds[slot] = -1;
    }
    close(fd);
    int rem = atomic_fetch_sub(&srv->active_clients, 1) - 1;
    if (rem == 0) {
        pthread_cond_broadcast(&srv->clients_cond);
    }
    pthread_mutex_unlock(&srv->clients_lock);
    return NULL;
}

static void *accept_thread_main(void *arg) {
    MarkeeServer *srv = (MarkeeServer *)arg;

    while (atomic_load(&srv->running)) {
        struct pollfd pfds[2] = {
            {.fd = srv->listen_fd, .events = POLLIN, .revents = 0},
            {.fd = atomic_load(&srv->local_fd), .events = POLLIN, .revents = 0},
        };
        int pr = poll(pfds, pfds[1].fd >= 0 ? 2 : 1, 100);
        if (pr <= 0) continue;

        for (int which = 0; which < 2; which++) {
            if (pfds[which].fd < 0 || !(pfds[which].revents & POLLIN)) continue;
            struct sockaddr_storage caddr;
            socklen_t clen = sizeof(caddr);
            int cfd = accept(pfds[which].fd, (struct sockaddr *)&caddr, &clen);
            if (cfd < 0) continue;

            int slot = -1;
            pthread_mutex_lock(&srv->clients_lock);
            for (int i = 0; i < MARKEE_MAX_CLIENTS; i++) {
                if (srv->client_fds[i] < 0) {
                    srv->client_fds[i] = cfd;
                    slot = i;
                    atomic_fetch_add(&srv->active_clients, 1);
                    break;
                }
            }
            pthread_mutex_unlock(&srv->clients_lock);

            if (slot < 0) {
                send_json(cfd, 503, "Service Unavailable",
                          "{\"error\":\"too many concurrent clients\"}", false);
                close(cfd);
                continue;
            }

            ClientCtx *ctx = malloc(sizeof(*ctx));
            if (!ctx) {
                pthread_mutex_lock(&srv->clients_lock);
                srv->client_fds[slot] = -1;
                close(cfd);
                if (atomic_fetch_sub(&srv->active_clients, 1) - 1 == 0) {
                    pthread_cond_broadcast(&srv->clients_cond);
                }
                pthread_mutex_unlock(&srv->clients_lock);
                continue;
            }
            ctx->srv = srv;
            ctx->client_fd = cfd;
            ctx->slot = slot;
            ctx->trusted = (which == 1);

            pthread_t tid;
            pthread_attr_t attr;
            pthread_attr_init(&attr);
            pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
            if (pthread_create(&tid, &attr, client_thread_main, ctx) != 0) {
                free(ctx);
                pthread_mutex_lock(&srv->clients_lock);
                srv->client_fds[slot] = -1;
                close(cfd);
                if (atomic_fetch_sub(&srv->active_clients, 1) - 1 == 0) {
                    pthread_cond_broadcast(&srv->clients_cond);
                }
                pthread_mutex_unlock(&srv->clients_lock);
            }
            pthread_attr_destroy(&attr);
        }
    }

    return NULL;
}

MarkeeServer *server_start_ex(MarkeeDisplay *disp, MarkeeAudio *audio,
                              const char *host, uint16_t port,
                              const char *auth_token) {
    if (!disp) return NULL;
    programs_set_audio(audio);
    if (!host || !*host) host = MARKEE_DEFAULT_HOST;

    /* Resolve host (IPv4 literal, IPv6 literal, or hostname) and bind the first usable address. */
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE | AI_NUMERICSERV;
    char port_str[8];
    snprintf(port_str, sizeof(port_str), "%u", (unsigned)port);

    struct addrinfo *res = NULL;
    int gai = getaddrinfo(host, port_str, &hints, &res);
    if (gai != 0) {
        fprintf(stderr, "Invalid bind host address '%s': %s\n", host, gai_strerror(gai));
        return NULL;
    }

    int fd = -1;
    int last_errno = 0;
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) {
            last_errno = errno;
            continue;
        }
        int opt = 1;
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
        if (bind(fd, ai->ai_addr, ai->ai_addrlen) == 0 && listen(fd, 32) == 0) {
            break;
        }
        last_errno = errno;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    if (fd < 0) {
        fprintf(stderr, "Failed to bind %s:%u: %s\n", host, (unsigned)port, strerror(last_errno));
        return NULL;
    }

    struct sockaddr_storage addr;
    socklen_t alen = sizeof(addr);
    if (getsockname(fd, (struct sockaddr *)&addr, &alen) == 0) {
        if (addr.ss_family == AF_INET) {
            port = ntohs(((struct sockaddr_in *)&addr)->sin_port);
        } else if (addr.ss_family == AF_INET6) {
            port = ntohs(((struct sockaddr_in6 *)&addr)->sin6_port);
        }
    }

    MarkeeServer *srv = calloc(1, sizeof(*srv));
    if (!srv) {
        close(fd);
        return NULL;
    }

    srv->disp = disp;
    srv->audio = audio;
    srv->listen_fd = fd;
    atomic_store(&srv->local_fd, -1);
    srv->port = port;
    snprintf(srv->host, sizeof(srv->host), "%s", host);
    if (auth_token && *auth_token) {
        snprintf(srv->auth_token, sizeof(srv->auth_token), "%s", auth_token);
    }
    atomic_store(&srv->running, true);
    atomic_store(&srv->active_clients, 0);
    for (int i = 0; i < MARKEE_MAX_CLIENTS; i++) {
        srv->client_fds[i] = -1;
    }
    if (pthread_mutex_init(&srv->auth_lock, NULL) != 0) {
        close(fd);
        free(srv);
        return NULL;
    }
    if (pthread_mutex_init(&srv->clients_lock, NULL) != 0) {
        pthread_mutex_destroy(&srv->auth_lock);
        close(fd);
        free(srv);
        return NULL;
    }
    if (pthread_cond_init(&srv->clients_cond, NULL) != 0) {
        pthread_mutex_destroy(&srv->clients_lock);
        pthread_mutex_destroy(&srv->auth_lock);
        close(fd);
        free(srv);
        return NULL;
    }

    if (pthread_create(&srv->accept_thread, NULL, accept_thread_main, srv) != 0) {
        perror("pthread_create");
        pthread_cond_destroy(&srv->clients_cond);
        pthread_mutex_destroy(&srv->clients_lock);
        pthread_mutex_destroy(&srv->auth_lock);
        close(fd);
        free(srv);
        return NULL;
    }

    return srv;
}

MarkeeServer *server_start(MarkeeDisplay *disp, const char *host, uint16_t port) {
    return server_start_ex(disp, NULL, host, port, NULL);
}

void server_set_token(MarkeeServer *srv, const char *token) {
    if (!srv) return;
    pthread_mutex_lock(&srv->auth_lock);
    if (token && *token) {
        snprintf(srv->auth_token, sizeof(srv->auth_token), "%s", token);
    } else {
        srv->auth_token[0] = '\0';
    }
    pthread_mutex_unlock(&srv->auth_lock);
}

uint16_t server_get_port(const MarkeeServer *srv) {
    return srv ? srv->port : 0;
}

bool server_attach_local_socket(MarkeeServer *srv, int fd, const char *path, bool owned) {
    if (!srv || fd < 0 || atomic_load(&srv->local_fd) >= 0) return false;
    snprintf(srv->local_path, sizeof(srv->local_path), "%s", path ? path : "");
    srv->local_owned = owned && path && *path;
    atomic_store(&srv->local_fd, fd);
    return true;
}

void server_set_app_queue(MarkeeServer *srv, MarkeeAppQueue *q) {
    if (srv) srv->appq = q;
}

void server_stop(MarkeeServer *srv) {
    if (!srv) return;
    atomic_store(&srv->running, false);
    if (srv->disp) {
        display_signal_shutdown(srv->disp);
    }
    if (srv->listen_fd >= 0) {
        shutdown(srv->listen_fd, SHUT_RDWR);
        close(srv->listen_fd);
        srv->listen_fd = -1;
    }
    pthread_join(srv->accept_thread, NULL);
    int lfd = atomic_exchange(&srv->local_fd, -1);
    if (lfd >= 0) {
        close(lfd);
        if (srv->local_owned) unlink(srv->local_path);
    }

    pthread_mutex_lock(&srv->clients_lock);
    for (int i = 0; i < MARKEE_MAX_CLIENTS; i++) {
        if (srv->client_fds[i] >= 0) {
            shutdown(srv->client_fds[i], SHUT_RDWR);
        }
    }
    while (atomic_load(&srv->active_clients) > 0) {
        pthread_cond_wait(&srv->clients_cond, &srv->clients_lock);
    }
    pthread_mutex_unlock(&srv->clients_lock);

    pthread_cond_destroy(&srv->clients_cond);
    pthread_mutex_destroy(&srv->clients_lock);
    pthread_mutex_destroy(&srv->auth_lock);
    free(srv);
}

bool server_fuzz_parse_http(const uint8_t *data, size_t len) {
    if (!data || len == 0) return false;
    SockReader reader;
    memset(&reader, 0, sizeof(reader));
    reader.fd = -1;
    size_t copy = len > sizeof(reader.buf) ? sizeof(reader.buf) : len;
    memcpy(reader.buf, data, copy);
    reader.len = copy;

    HttpRequest req;
    int rc = read_http_request(&reader, &req);
    if (rc == READ_OK) {
        char val[128];
        (void)query_get(req.query, "color", val, sizeof(val));
        (void)query_get(req.query, "token", val, sizeof(val));
        (void)query_get(req.query, "transition", val, sizeof(val));
        (void)query_get(req.query, "melody", val, sizeof(val));
        free(req.body);
        return true;
    }
    free(req.body);
    return false;
}
