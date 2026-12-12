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
#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"
#include "lua_hooks_gen.h"
#include "mdns.h"

#define HOOK_HTTP_TIMEOUT_MS         2000
#define HOOK_MDNS_TIMEOUT_MS         800
#define HOOK_MDNS_CACHE_TTL_SEC      60.0
#define HOOK_DEFAULT_SCROLL_SPEED    26
#define HOOK_DEFAULT_MAX_CHARS       140
#define HOOK_DEFAULT_CLEAR_AFTER     30.0
#define HOOK_MAX_STDIN_BYTES         (16 * 1024 * 1024)
#define HOOK_MAX_HTTP_RESP_BYTES     (256 * 1024)
#define HOOK_MAX_FILE_READ_BYTES     (4 * 1024 * 1024)
#define HOOK_JSON_MAX_DEPTH          64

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

static size_t json_escape_into(const char *s, char *out, size_t out_size) {
    if (!out || out_size < 3) return 0;
    size_t o = 0;
    out[o++] = '"';
    if (s) {
        for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
            const char *esc = NULL;
            switch (*p) {
                case '"':  esc = "\\\""; break;
                case '\\': esc = "\\\\"; break;
                case '\b': esc = "\\b";  break;
                case '\f': esc = "\\f";  break;
                case '\n': esc = "\\n";  break;
                case '\r': esc = "\\r";  break;
                case '\t': esc = "\\t";  break;
                default:   break;
            }
            if (esc) {
                if (o + 3 >= out_size) break;
                out[o++] = esc[0];
                out[o++] = esc[1];
            } else if (*p < 0x20) {
                if (o + 7 >= out_size) break;
                o += (size_t)snprintf(out + o, out_size - o, "\\u%04x", (unsigned)*p);
            } else {
                if (o + 2 >= out_size) break;
                out[o++] = (char)*p;
            }
        }
    }
    out[o++] = '"';
    out[o] = '\0';
    return o;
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

    char key_json[300];
    json_escape_into(key, key_json, sizeof(key_json));
    char cache_json[768];
    int n = snprintf(cache_json, sizeof(cache_json),
                     "{\"key\":%s,\"url\":\"http://%s:%s\",\"ts\":%.6f}",
                     key_json, host_out, port_out, wall_time_now());
    if (n > 0 && (size_t)n < sizeof(cache_json)) {
        write_file_atomic(cpath, cache_json, (size_t)n);
    }
    return true;
}

/* ============================================================================
 * Embedded Lua bridge (`examples/lua/hooks.lua`)
 * ============================================================================ */

typedef struct {
    const HookRunOpts *opts;
    HookRunOpts eff_opts;
    char retry_host[256];
    char retry_port[16];
} HookLuaCtx;

static void json_push_lua(lua_State *L, const JsonValue *v, int depth) {
    if (!v || depth > HOOK_JSON_MAX_DEPTH) {
        lua_pushnil(L);
        return;
    }
    switch (v->type) {
        case JSON_NULL:
            lua_pushnil(L);
            break;
        case JSON_BOOL:
            lua_pushboolean(L, v->u.bval ? 1 : 0);
            break;
        case JSON_NUMBER: {
            double d = v->u.nval;
            if (isfinite(d) && floor(d) == d && fabs(d) < 9e15) {
                lua_pushinteger(L, (lua_Integer)d);
            } else {
                lua_pushnumber(L, d);
            }
            break;
        }
        case JSON_STRING:
            lua_pushstring(L, v->u.sval ? v->u.sval : "");
            break;
        case JSON_ARRAY: {
            lua_createtable(L, (int)v->u.arr.count, 0);
            lua_checkstack(L, 4);
            for (size_t i = 0; i < v->u.arr.count; i++) {
                json_push_lua(L, v->u.arr.items[i], depth + 1);
                lua_rawseti(L, -2, (lua_Integer)(i + 1));
            }
            break;
        }
        case JSON_OBJECT: {
            lua_createtable(L, 0, (int)v->u.obj.count);
            lua_checkstack(L, 4);
            for (size_t i = 0; i < v->u.obj.count; i++) {
                const char *k = v->u.obj.entries[i].key;
                if (k) {
                    lua_pushstring(L, k);
                    json_push_lua(L, v->u.obj.entries[i].value, depth + 1);
                    lua_rawset(L, -3);
                }
            }
            break;
        }
    }
}

static int l_measure_text(lua_State *L) {
    const char *text = luaL_optstring(L, 1, "");
    const char *font = luaL_optstring(L, 2, "prop");
    lua_pushinteger(L, draw_measure_text(text, font));
    return 1;
}

static int l_json_decode(lua_State *L) {
    size_t len = 0;
    const char *s = luaL_checklstring(L, 1, &len);
    JsonValue *v = json_parse(s, len, NULL, 0);
    if (!v) {
        lua_pushnil(L);
        return 1;
    }
    json_push_lua(L, v, 0);
    json_free(v);
    return 1;
}

static int l_wall_time(lua_State *L) {
    lua_pushnumber(L, wall_time_now());
    return 1;
}

static int l_tmp_dir(lua_State *L) {
    const char *override_dir = lua_isstring(L, 1) ? lua_tostring(L, 1) : NULL;
    lua_pushstring(L, get_tmp_dir(override_dir));
    return 1;
}

static int l_read_file(lua_State *L) {
    const char *path = luaL_checkstring(L, 1);
    lua_Integer max_b = luaL_optinteger(L, 2, 256 * 1024);
    if (max_b <= 0) max_b = 4096;
    if (max_b > HOOK_MAX_FILE_READ_BYTES) max_b = HOOK_MAX_FILE_READ_BYTES;

    size_t len = 0;
    char *raw = read_file_all(path, (size_t)max_b, &len);
    if (!raw) {
        lua_pushnil(L);
        return 1;
    }
    lua_pushlstring(L, raw, len);
    free(raw);
    return 1;
}

static int l_write_file(lua_State *L) {
    const char *path = luaL_checkstring(L, 1);
    size_t len = 0;
    const char *data = luaL_checklstring(L, 2, &len);
    lua_pushboolean(L, write_file_atomic(path, data, len) ? 1 : 0);
    return 1;
}

static int l_tail_file(lua_State *L) {
    const char *path = luaL_checkstring(L, 1);
    int64_t offset = (int64_t)luaL_optinteger(L, 2, 0);
    int64_t max_tail = (int64_t)luaL_optinteger(L, 3, 65536);
    int64_t max_read = (int64_t)luaL_optinteger(L, 4, HOOK_MAX_FILE_READ_BYTES);
    if (max_tail <= 0) max_tail = 65536;
    if (max_read <= 0 || max_read > HOOK_MAX_FILE_READ_BYTES) {
        max_read = HOOK_MAX_FILE_READ_BYTES;
    }

    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
        lua_pushnil(L);
        return 1;
    }
    int64_t size = (int64_t)st.st_size;
    if (offset < 0 || offset > size) offset = 0;

    bool skip_partial = false;
    if (offset == 0 && size > max_tail) {
        offset = size - max_tail;
        skip_partial = true;
    }
    if (offset == size) {
        lua_pushnil(L);
        return 1;
    }

    int64_t to_read = size - offset;
    if (to_read > max_read) {
        offset = size - max_read;
        to_read = max_read;
        skip_partial = true;
    }

    FILE *fp = fopen(path, "rb");
    if (!fp) {
        lua_pushnil(L);
        return 1;
    }
    if (fseeko(fp, (off_t)offset, SEEK_SET) != 0) {
        fclose(fp);
        lua_pushnil(L);
        return 1;
    }

    char *chunk = malloc((size_t)to_read + 1);
    if (!chunk) {
        fclose(fp);
        lua_pushnil(L);
        return 1;
    }
    size_t got = fread(chunk, 1, (size_t)to_read, fp);
    fclose(fp);

    size_t last_nl = SIZE_MAX;
    for (size_t i = got; i > 0; i--) {
        if (chunk[i - 1] == '\n') {
            last_nl = i - 1;
            break;
        }
    }
    if (last_nl == SIZE_MAX) {
        free(chunk);
        lua_pushnil(L);
        return 1;
    }

    lua_pushlstring(L, chunk, last_nl + 1);
    lua_pushinteger(L, (lua_Integer)(offset + (int64_t)(last_nl + 1)));
    lua_pushboolean(L, skip_partial ? 1 : 0);
    free(chunk);
    return 3;
}

static int l_get_info(lua_State *L) {
    HookLuaCtx *ctx = lua_touserdata(L, lua_upvalueindex(1));
    if (!ctx || !ctx->opts) {
        lua_pushnil(L);
        return 1;
    }

    char *body = NULL;
    size_t body_len = 0;
    if (!hook_http_request(&ctx->eff_opts, "GET", "/info", NULL, 0, &body, &body_len)) {
        bool recovered = false;
        if (ctx->opts->mdns_retry) {
            invalidate_mdns_cache();
            int tmo = ctx->opts->discover_timeout_ms > 0
                          ? ctx->opts->discover_timeout_ms
                          : HOOK_MDNS_TIMEOUT_MS;
            if (discover_mdns_cached(ctx->opts->discover_filter, tmo, false,
                                     ctx->retry_host, sizeof(ctx->retry_host),
                                     ctx->retry_port, sizeof(ctx->retry_port)) &&
                (strcmp(ctx->retry_host, ctx->opts->host) != 0 ||
                 strcmp(ctx->retry_port, ctx->opts->port) != 0)) {
                ctx->eff_opts.host = ctx->retry_host;
                ctx->eff_opts.port = ctx->retry_port;
                recovered = hook_http_request(&ctx->eff_opts, "GET", "/info",
                                              NULL, 0, &body, &body_len);
            }
        }
        if (!recovered) {
            lua_pushnil(L);
            return 1;
        }
    }

    lua_pushlstring(L, body ? body : "", body_len);
    free(body);
    return 1;
}

static int l_post(lua_State *L) {
    HookLuaCtx *ctx = lua_touserdata(L, lua_upvalueindex(1));
    if (!ctx || !ctx->opts) {
        lua_pushboolean(L, 0);
        return 1;
    }
    const char *path = luaL_checkstring(L, 1);
    size_t body_len = 0;
    const char *body = luaL_optlstring(L, 2, "", &body_len);
    bool ok = hook_http_request(&ctx->eff_opts, "POST", path, body, body_len, NULL, NULL);
    lua_pushboolean(L, ok ? 1 : 0);
    return 1;
}

/* Open a fresh sandboxed Lua state with `hooks.lua` loaded; leaves module table M at stack index 1. */
static lua_State *hook_lua_open(HookLuaCtx *ctx) {
    lua_State *L = luaL_newstate();
    if (!L) return NULL;

    luaL_requiref(L, LUA_GNAME, luaopen_base, 1);
    lua_pop(L, 1);
    luaL_requiref(L, LUA_STRLIBNAME, luaopen_string, 1);
    lua_pop(L, 1);
    luaL_requiref(L, LUA_TABLIBNAME, luaopen_table, 1);
    lua_pop(L, 1);
    luaL_requiref(L, LUA_MATHLIBNAME, luaopen_math, 1);
    lua_pop(L, 1);

    static const luaL_Reg HOOK_HOST_FUNCS[] = {
        {"measure_text", l_measure_text},
        {"json_decode",  l_json_decode},
        {"wall_time",    l_wall_time},
        {"tmp_dir",      l_tmp_dir},
        {"read_file",    l_read_file},
        {"write_file",   l_write_file},
        {"tail_file",    l_tail_file},
        {"get_info",     l_get_info},
        {"post",         l_post},
        {NULL,           NULL},
    };
    lua_createtable(L, 0, (int)(sizeof(HOOK_HOST_FUNCS) / sizeof(HOOK_HOST_FUNCS[0])));
    lua_pushlightuserdata(L, ctx);
    luaL_setfuncs(L, HOOK_HOST_FUNCS, 1);
    lua_setglobal(L, "hook_host");

    if (luaL_loadbufferx(L, (const char *)LUA_PROG_HOOKS, LUA_PROG_HOOKS_LEN,
                         "@hooks.lua", "t") != LUA_OK ||
        lua_pcall(L, 0, 1, 0) != LUA_OK ||
        !lua_istable(L, -1)) {
        lua_close(L);
        return NULL;
    }
    return L;
}

static void copy_lua_str(lua_State *L, int idx, char *out, size_t out_size) {
    if (!out || out_size == 0) return;
    size_t len = 0;
    const char *s = lua_tolstring(L, idx, &len);
    if (!s) {
        out[0] = '\0';
        return;
    }
    if (len >= out_size) len = out_size - 1;
    memcpy(out, s, len);
    out[len] = '\0';
}

/* ============================================================================
 * Public pure text & layout helpers (delegated to embedded hooks.lua)
 * ============================================================================ */

void hook_elapsed_text(double seconds, bool upper, char *out, size_t out_size) {
    if (!out || out_size == 0) return;
    out[0] = '\0';
    lua_State *L = hook_lua_open(NULL);
    if (!L) return;
    lua_getfield(L, 1, "elapsed_text");
    lua_pushnumber(L, seconds);
    lua_pushboolean(L, upper ? 1 : 0);
    if (lua_pcall(L, 2, 1, 0) == LUA_OK) {
        copy_lua_str(L, -1, out, out_size);
    }
    lua_close(L);
}

void hook_sanitize_3x5(const char *in, char *out, size_t out_size) {
    if (!out || out_size == 0) return;
    out[0] = '\0';
    if (!in || !*in) return;
    lua_State *L = hook_lua_open(NULL);
    if (!L) return;
    lua_getfield(L, 1, "sanitize_3x5");
    lua_pushstring(L, in);
    if (lua_pcall(L, 1, 1, 0) == LUA_OK) {
        copy_lua_str(L, -1, out, out_size);
    }
    lua_close(L);
}

void hook_sanitize_ascii(const char *in, char *out, size_t out_size) {
    if (!out || out_size == 0) return;
    out[0] = '\0';
    if (!in || !*in) return;
    lua_State *L = hook_lua_open(NULL);
    if (!L) return;
    lua_getfield(L, 1, "sanitize_ascii");
    lua_pushstring(L, in);
    if (lua_pcall(L, 1, 1, 0) == LUA_OK) {
        copy_lua_str(L, -1, out, out_size);
    }
    lua_close(L);
}

void hook_truncate_text(const char *in, int max_chars, char *out, size_t out_size) {
    if (!out || out_size == 0) return;
    out[0] = '\0';
    if (!in || !*in) return;
    lua_State *L = hook_lua_open(NULL);
    if (!L) return;
    lua_getfield(L, 1, "truncate_text");
    lua_pushstring(L, in);
    lua_pushinteger(L, max_chars);
    if (lua_pcall(L, 2, 1, 0) == LUA_OK) {
        copy_lua_str(L, -1, out, out_size);
    }
    lua_close(L);
}

void hook_clean_prose(const char *in, int max_chars, bool last_paragraph, bool strip_xml,
                      char *out, size_t out_size) {
    if (!out || out_size == 0) return;
    out[0] = '\0';
    if (!in || !*in) return;
    lua_State *L = hook_lua_open(NULL);
    if (!L) return;
    lua_getfield(L, 1, "clean_prose");
    lua_pushstring(L, in);
    lua_pushinteger(L, max_chars);
    lua_pushboolean(L, last_paragraph ? 1 : 0);
    lua_pushboolean(L, strip_xml ? 1 : 0);
    if (lua_pcall(L, 4, 1, 0) == LUA_OK) {
        copy_lua_str(L, -1, out, out_size);
    }
    lua_close(L);
}

void hook_wrap_two_lines(const char *text, int max_px,
                         char *line1, size_t line1_size,
                         char *line2, size_t line2_size) {
    if (line1 && line1_size > 0) line1[0] = '\0';
    if (line2 && line2_size > 0) line2[0] = '\0';
    if (!text || !*text) return;
    lua_State *L = hook_lua_open(NULL);
    if (!L) return;
    lua_getfield(L, 1, "wrap_two_lines");
    lua_pushstring(L, text);
    lua_pushinteger(L, max_px);
    if (lua_pcall(L, 2, 2, 0) == LUA_OK) {
        copy_lua_str(L, -2, line1, line1_size);
        copy_lua_str(L, -1, line2, line2_size);
    }
    lua_close(L);
}

void hook_build_header(const char *project, const char *label, const char *counts_tag,
                       int clip_w, char *out, size_t out_size) {
    if (!out || out_size == 0) return;
    out[0] = '\0';
    lua_State *L = hook_lua_open(NULL);
    if (!L) return;
    lua_getfield(L, 1, "build_header");
    lua_pushstring(L, project ? project : "");
    lua_pushstring(L, label ? label : "");
    lua_pushstring(L, counts_tag ? counts_tag : "");
    lua_pushinteger(L, clip_w);
    if (lua_pcall(L, 4, 1, 0) == LUA_OK) {
        copy_lua_str(L, -1, out, out_size);
    }
    lua_close(L);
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

    lua_State *L = hook_lua_open(NULL);
    if (!L) return false;

    lua_getfield(L, 1, "build_screen_json");
    lua_pushstring(L, project ? project : "");
    lua_pushstring(L, label ? label : "");
    lua_pushstring(L, counts_tag ? counts_tag : "");
    lua_pushstring(L, icon ? icon : "");
    lua_pushstring(L, color ? color : "");
    lua_pushstring(L, primary ? primary : "");
    lua_pushstring(L, detail ? detail : "");
    lua_pushinteger(L, width);
    lua_pushinteger(L, height);
    lua_pushinteger(L, small_h);
    lua_pushinteger(L, prop_h);
    lua_pushinteger(L, scroll_speed);
    lua_pushinteger(L, max_chars);

    bool ok = false;
    if (lua_pcall(L, 13, 1, 0) == LUA_OK) {
        size_t len = 0;
        const char *s = lua_tolstring(L, -1, &len);
        if (s) {
            char *copy = malloc(len + 1);
            if (copy) {
                memcpy(copy, s, len);
                copy[len] = '\0';
                *out_json = copy;
                *out_len = len;
                ok = true;
            }
        }
    }
    lua_close(L);
    return ok;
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

    HookLuaCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.opts = opts;
    ctx.eff_opts = *opts;

    lua_State *L = hook_lua_open(&ctx);
    if (!L) return false;

    lua_getfield(L, 1, "handle_event");
    lua_pushlstring(L, stdin_json, stdin_len);

    lua_createtable(L, 0, 9);
    lua_pushstring(L, opts->kind == MARKEE_HOOK_CODEX ? "codex" :
                      opts->kind == MARKEE_HOOK_ANTIGRAVITY ? "antigravity" : "claude");
    lua_setfield(L, -2, "kind");
    lua_pushboolean(L, (opts->host && *opts->host && opts->port && *opts->port) ? 1 : 0);
    lua_setfield(L, -2, "has_target");
    lua_pushstring(L, opts->label ? opts->label : "");
    lua_setfield(L, -2, "label");
    if (opts->state_dir && *opts->state_dir) {
        lua_pushstring(L, opts->state_dir);
    } else {
        lua_pushnil(L);
    }
    lua_setfield(L, -2, "state_dir");
    lua_pushboolean(L, opts->mute ? 1 : 0);
    lua_setfield(L, -2, "mute");
    lua_pushinteger(L, opts->scroll_speed);
    lua_setfield(L, -2, "scroll_speed");
    lua_pushinteger(L, opts->max_chars);
    lua_setfield(L, -2, "max_chars");
    lua_pushnumber(L, opts->clear_after);
    lua_setfield(L, -2, "clear_after");
    lua_pushnumber(L, opts->now_override);
    lua_setfield(L, -2, "now_override");

    bool ok = false;
    if (lua_pcall(L, 2, 2, 0) == LUA_OK) {
        ok = lua_toboolean(L, -2) != 0;
        if (resp_buf && resp_size > 0 && lua_isstring(L, -1)) {
            copy_lua_str(L, -1, resp_buf, resp_size);
        }
    }

    lua_close(L);
    return ok;
}

/* ============================================================================
 * CLI entry point (`markee claude-hook` / `markee codex-hook` / `markee antigravity-hook`)
 * ============================================================================ */

static void print_hook_usage(MarkeeHookKind kind, const char *prog, const char *cmd) {
    const char *agent = kind == MARKEE_HOOK_CODEX ? "OpenAI Codex" :
                        kind == MARKEE_HOOK_CLAUDE ? "Claude Code" : "Google Antigravity";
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
                          : kind == MARKEE_HOOK_CODEX ? "codex-hook"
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
