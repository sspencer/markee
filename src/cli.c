#define _POSIX_C_SOURCE 200809L

#include "cli.h"

#include <ctype.h>
#include <errno.h>
#include <netdb.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "config.h"
#include "hooks.h"
#include "ini.h"
#include "json.h"
#include "ipc.h"
#include "keychain.h"
#include "mdns.h"

bool cli_is_subcommand(const char *arg) {
    if (!arg || !*arg) return false;
    static const char *const CMDS[] = {
        "say", "notify", "gif", "timer", "clock", "alert", "clear", "demo", "run", "info", "draw", "discover",
        "claude-hook", "claude-hooks", "codex-hook", "codex-hooks", "antigravity-hook", "antigravity-hooks"
    };
    for (size_t i = 0; i < sizeof(CMDS) / sizeof(CMDS[0]); i++) {
        if (strcmp(arg, CMDS[i]) == 0) return true;
    }
    return false;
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

/* mDNS match callback: ctx is the --discover=NAME filter (NULL/"" = any display). */
static bool discover_match(const MarkeeMdnsService *svc, void *ctx) {
    const char *filter = (const char *)ctx;
    if (!filter || !*filter) return true;
    return contains_ci(svc->name, filter) || contains_ci(svc->host, filter);
}

bool cli_parse_duration_sec(const char *s, double *out_sec) {
    if (!s || !*s || !out_sec) return false;
    const char *p = s;
    double total = 0.0;
    bool any = false;
    while (*p) {
        if (!isdigit((unsigned char)*p) && *p != '.') return false;
        char *end = NULL;
        double v = strtod(p, &end);
        if (end == p || v < 0.0) return false;
        p = end;
        double mult = 1.0;
        if (*p == 'h' || *p == 'H') { mult = 3600.0; p++; }
        else if (*p == 'm' || *p == 'M') { mult = 60.0; p++; }
        else if (*p == 's' || *p == 'S') { mult = 1.0; p++; }
        else if (*p != '\0') return false;
        total += v * mult;
        any = true;
    }
    if (!any || !(total > 0.0) || total > 359999.0) return false;
    *out_sec = total;
    return true;
}

static void url_enc(const char *in, char *out, size_t out_size) {
    static const char HEX[] = "0123456789ABCDEF";
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)(in ? in : ""); *p; p++) {
        if (isalnum(*p) || *p == '-' || *p == '_' || *p == '.' || *p == '~') {
            if (o + 1 >= out_size) break;
            out[o++] = (char)*p;
        } else {
            if (o + 3 >= out_size) break;
            out[o++] = '%';
            out[o++] = HEX[(*p >> 4) & 0xF];
            out[o++] = HEX[*p & 0xF];
        }
    }
    out[o] = '\0';
}

/* Read a whole file (or stdin for "-") into a malloc'd buffer of at most max_len bytes. */
static bool read_input(const char *path, size_t max_len, uint8_t **out, size_t *out_len) {
    bool use_stdin = strcmp(path, "-") == 0;
    FILE *fp = use_stdin ? stdin : fopen(path, "rb");
    if (!fp) {
        perror(path);
        return false;
    }
    size_t cap = 4096, len = 0;
    uint8_t *buf = malloc(cap);
    bool ok = buf != NULL;
    while (ok) {
        if (len == cap) {
            if (cap > max_len) break;
            cap *= 2;
            uint8_t *nb = realloc(buf, cap);
            if (!nb) { ok = false; break; }
            buf = nb;
        }
        size_t n = fread(buf + len, 1, cap - len, fp);
        len += n;
        if (n == 0) {
            if (ferror(fp)) ok = false;
            break;
        }
    }
    if (!use_stdin) fclose(fp);
    if (ok && (len == 0 || len > max_len)) {
        fprintf(stderr, "markee: %s is empty or exceeds %zu bytes\n",
                use_stdin ? "stdin" : path, max_len);
        ok = false;
    }
    if (!ok) {
        free(buf);
        return false;
    }
    *out = buf;
    *out_len = len;
    return true;
}

/* For a loopback target, the local control socket of the markee on that port (ipc.h): it needs
 * no token and works even when markee was bound to another address. -1 if there is none. */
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
    return ipc_connect(path);
}

static int connect_tcp(const char *host, const char *port);
static int http_exchange(int fd, const char *host, const char *port, const char *token,
                         const char *method, const char *path,
                         const char *content_type, const void *body, size_t body_len);

static int http_call(const char *host, const char *port, const char *token,
                     const char *method, const char *path,
                     const char *content_type, const void *body, size_t body_len) {
    int fd = connect_control_socket(host, port);
    if (fd < 0) fd = connect_tcp(host, port);
    if (fd < 0) return 1;
    return http_exchange(fd, host, port, token, method, path, content_type, body, body_len);
}

static int connect_tcp(const char *host, const char *port) {
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    int rc = getaddrinfo(host, port, &hints, &res);
    if (rc != 0) {
        fprintf(stderr, "markee: cannot resolve %s:%s (%s)\n", host, port, gai_strerror(rc));
        return -1;
    }

    int fd = -1;
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) continue;
        struct timeval tv = {.tv_sec = 5, .tv_usec = 0};
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0) break;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);

    if (fd < 0) {
        fprintf(stderr, "markee: could not connect to http://%s:%s\n", host, port);
        return -1;
    }
    return fd;
}

static int http_exchange(int fd, const char *host, const char *port, const char *token,
                         const char *method, const char *path,
                         const char *content_type, const void *body, size_t body_len) {
    char auth_hdr[320] = {0};
    if (token && *token) {
        int an = snprintf(auth_hdr, sizeof(auth_hdr), "Authorization: Bearer %s\r\n", token);
        if (an <= 0 || (size_t)an >= sizeof(auth_hdr)) {
            fprintf(stderr, "markee: auth token too long\n");
            close(fd);
            return 1;
        }
    }
    bool is_v6 = strchr(host, ':') != NULL;
    char hdr[1024];
    int hlen = snprintf(hdr, sizeof(hdr),
                        "%s %s HTTP/1.1\r\n"
                        "Host: %s%s%s:%s\r\n"
                        "Content-Type: %s\r\n"
                        "Content-Length: %zu\r\n"
                        "%s"
                        "Connection: close\r\n"
                        "\r\n",
                        method, path, is_v6 ? "[" : "", host, is_v6 ? "]" : "", port,
                        content_type ? content_type : "application/octet-stream",
                        body_len, auth_hdr);
    if (hlen <= 0 || (size_t)hlen >= sizeof(hdr)) {
        close(fd);
        return 1;
    }

    const uint8_t *p = (const uint8_t *)hdr;
    size_t rem = (size_t)hlen;
    while (rem > 0) {
        ssize_t n = send(fd, p, rem, 0);
        if (n <= 0) { close(fd); return 1; }
        p += (size_t)n;
        rem -= (size_t)n;
    }
    if (body && body_len > 0) {
        p = (const uint8_t *)body;
        rem = body_len;
        while (rem > 0) {
            ssize_t n = send(fd, p, rem, 0);
            if (n <= 0) { close(fd); return 1; }
            p += (size_t)n;
            rem -= (size_t)n;
        }
    }

    size_t cap = 4096, got = 0;
    char *resp = malloc(cap);
    if (!resp) { close(fd); return 1; }
    for (;;) {
        if (got + 1 >= cap) {
            cap *= 2;
            char *nr = realloc(resp, cap);
            if (!nr) { free(resp); close(fd); return 1; }
            resp = nr;
        }
        ssize_t n = recv(fd, resp + got, cap - got - 1, 0);
        if (n <= 0) break;
        got += (size_t)n;
    }
    resp[got] = '\0';
    close(fd);

    int status = 0;
    sscanf(resp, "HTTP/1.%*d %d", &status);
    char *sep = strstr(resp, "\r\n\r\n");
    const char *rbody = sep ? sep + 4 : resp;
    if (status >= 200 && status < 300) {
        if (*rbody) printf("%s\n", rbody);
        free(resp);
        return 0;
    }
    fprintf(stderr, "HTTP %d: %s\n", status, rbody);
    free(resp);
    return 1;
}

/* "/draw", optionally with ?transition=T[&transition_ms=MS]. */
static void build_draw_path(char *path, size_t size, const char *transition, int transition_ms) {
    if (!transition) {
        snprintf(path, size, "/draw");
        return;
    }
    char etr[32];
    url_enc(transition, etr, sizeof(etr));
    if (transition_ms > 0) {
        snprintf(path, size, "/draw?transition=%s&transition_ms=%d", etr, transition_ms);
    } else {
        snprintf(path, size, "/draw?transition=%s", etr);
    }
}

int cli_run(int argc, char **argv) {
    const char *cmd = argv[1];

    if (strcmp(cmd, "claude-hook") == 0 || strcmp(cmd, "claude-hooks") == 0) {
        return hooks_run(MARKEE_HOOK_CLAUDE, argc, argv);
    }
    if (strcmp(cmd, "codex-hook") == 0 || strcmp(cmd, "codex-hooks") == 0) {
        return hooks_run(MARKEE_HOOK_CODEX, argc, argv);
    }
    if (strcmp(cmd, "antigravity-hook") == 0 || strcmp(cmd, "antigravity-hooks") == 0) {
        return hooks_run(MARKEE_HOOK_ANTIGRAVITY, argc, argv);
    }

    /* Connection settings, lowest to highest precedence: built-in defaults,
     * config.ini (the same file the display reads), MARKEE_* env vars, flags. */
    const char *config_arg = NULL;
    bool no_config = false;
    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--no-config") == 0) {
            no_config = true;
        } else if (strcmp(argv[i], "--config") == 0 && i + 1 < argc) {
            config_arg = argv[++i];
        }
    }
    MarkeeConfig cfg;
    markee_config_defaults(&cfg);
    if (!no_config) {
        char default_path[1024] = {0};
        const char *cpath = config_arg;
        if (!cpath && markee_config_default_path(default_path, sizeof(default_path))) {
            cpath = default_path;
        }
        if (cpath) {
            bool not_found = false;
            char cerr[512] = {0};
            if (!markee_config_load_file(cpath, &cfg, &not_found, cerr, sizeof(cerr)) &&
                (config_arg || !not_found)) {
                fprintf(stderr, "markee: %s (%s): %s\n",
                        config_arg ? "config error" : "config warning", cpath, cerr);
                if (config_arg) return 1;
            }
        }
    }

    /* A wildcard bind address is not connectable; talk to loopback instead. */
    const char *host = cfg.host;
    if (!*host || strcmp(host, "0.0.0.0") == 0) host = "127.0.0.1";
    else if (strcmp(host, "::") == 0) host = "::1";
    char cfg_port[8];
    snprintf(cfg_port, sizeof(cfg_port), "%u", (unsigned)cfg.port);
    const char *port = cfg_port;
    char keychain_token[256] = {0};
    const char *token = cfg.token[0] ? cfg.token : NULL;
    if (!token && !no_config && !config_arg &&
        markee_keychain_get_token(keychain_token, sizeof(keychain_token))) {
        token = keychain_token;
    }
    const char *label = cfg.label[0] ? cfg.label : NULL;

    const char *env = getenv("MARKEE_HOST");
    if (env && *env) host = env;
    env = getenv("MARKEE_PORT");
    if (env && *env) port = env;
    env = getenv("MARKEE_TOKEN");
    if (env && *env) token = env;
    env = getenv("MARKEE_LABEL");
    if (env && *env) label = env;

    const char *positional = NULL;
    const char *color = "warmwhite";
    const char *bg = "black";
    const char *border = NULL;
    const char *font = "6x8";
    const char *fill = "black";
    const char *fit = "crop";
    const char *sound = NULL;
    const char *format = "24h";
    const char *city = NULL;            /* run weather */
    const char *units = NULL;           /* run weather: c or f */
    int clock_24h = -1;                 /* run clock: -1 = config default */
    const char *lat = NULL;             /* run sky: latitude */
    const char *lon = NULL;             /* run sky: longitude */
    const char *targets = NULL;         /* run uptime: targets */
    const char *ics = NULL;             /* run next_meeting: .ics path or URL */
    const char *repo = NULL;            /* run git_watch / pr_watch: repo */
    const char *github = NULL;          /* run git_watch: owner/repo */
    const char *pr_num = NULL;          /* run pr_watch: PR number or branch */
    const char *log_path = NULL;        /* run log_watch: log file path */
    const char *log_match = NULL;       /* run log_watch: Lua match pattern */
    const char *transition = NULL;
    int transition_ms = 0;              /* 0 = server default (250 ms) */
    double ttl = 5.0;
    double speed = 1.0;
    bool speed_set = false;
    int loop = -1;
    int volume = 100;
    bool scroll = false;
    bool has_bar = true;
    bool use_discover = false;
    const char *discover_filter = NULL;
    int discover_timeout_ms = 1200;
    bool json_output = false;

    for (int i = 2; i < argc; i++) {
        if ((strcmp(argv[i], "-H") == 0 || strcmp(argv[i], "--host") == 0) && i + 1 < argc) {
            host = argv[++i];
        } else if ((strcmp(argv[i], "-p") == 0 || strcmp(argv[i], "--port") == 0) && i + 1 < argc) {
            port = argv[++i];
        } else if (strcmp(argv[i], "--token") == 0 && i + 1 < argc) {
            token = argv[++i];
        } else if (strcmp(argv[i], "--label") == 0 && i + 1 < argc) {
            label = argv[++i];
            if (!*label) label = NULL;
        } else if (strcmp(argv[i], "--no-label") == 0) {
            label = NULL;
        } else if (strcmp(argv[i], "--discover") == 0) {
            use_discover = true;
        } else if (strncmp(argv[i], "--discover=", 11) == 0) {
            use_discover = true;
            discover_filter = argv[i] + 11;
        } else if (strcmp(argv[i], "--timeout") == 0 && i + 1 < argc) {
            const char *v = argv[++i];
            char *end = NULL;
            long ms = strtol(v, &end, 10);
            if (end == v || *end != '\0' || ms < 50 || ms > 10000) {
                fprintf(stderr, "markee %s: --timeout must be an integer 50..10000 ms (got '%s')\n", cmd, v);
                return 1;
            }
            discover_timeout_ms = (int)ms;
        } else if (strcmp(argv[i], "--json") == 0) {
            json_output = true;
        } else if (strcmp(argv[i], "--config") == 0 && i + 1 < argc) {
            i++; /* handled above */
        } else if (strcmp(argv[i], "--no-config") == 0) {
            /* handled above */
        } else if ((strcmp(argv[i], "-c") == 0 || strcmp(argv[i], "--color") == 0) && i + 1 < argc) {
            color = argv[++i];
        } else if (strcmp(argv[i], "--bg") == 0 && i + 1 < argc) {
            bg = argv[++i];
        } else if (strcmp(argv[i], "--border") == 0 && i + 1 < argc) {
            border = argv[++i];
        } else if (strcmp(argv[i], "--font") == 0 && i + 1 < argc) {
            font = argv[++i];
        } else if (strcmp(argv[i], "--fill") == 0 && i + 1 < argc) {
            fill = argv[++i];
        } else if (strcmp(argv[i], "--fit") == 0 && i + 1 < argc) {
            fit = argv[++i];
        } else if (strcmp(argv[i], "--ttl") == 0 && i + 1 < argc) {
            const char *v = argv[++i];
            char *end = NULL;
            double d = strtod(v, &end);
            if (end == v || *end != '\0' || !(d > 0.0 && d <= 86400.0)) {
                fprintf(stderr, "markee %s: --ttl must be a number in (0, 86400] (got '%s')\n", cmd, v);
                return 1;
            }
            ttl = d;
        } else if (strcmp(argv[i], "--speed") == 0 && i + 1 < argc) {
            const char *v = argv[++i];
            char *end = NULL;
            double d = strtod(v, &end);
            if (end == v || *end != '\0' || !(d > 0.0 && d <= 1000.0)) {
                fprintf(stderr, "markee %s: --speed must be a positive number (got '%s')\n", cmd, v);
                return 1;
            }
            speed = d;
            speed_set = true;
        } else if (strcmp(argv[i], "--loop") == 0 && i + 1 < argc) {
            const char *v = argv[++i];
            char *end = NULL;
            long lv = strtol(v, &end, 10);
            if (end == v || *end != '\0' || lv < 0 || lv > 1000000) {
                fprintf(stderr, "markee %s: --loop must be a non-negative integer (got '%s')\n", cmd, v);
                return 1;
            }
            loop = (int)lv;
        } else if (strcmp(argv[i], "--sound") == 0 && i + 1 < argc) {
            sound = argv[++i];
        } else if (strcmp(argv[i], "--chime") == 0) {
            sound = "chime";
        } else if (strcmp(argv[i], "--ding") == 0) {
            sound = "ding";
        } else if (strcmp(argv[i], "--bell") == 0) {
            sound = "bell";
        } else if (strcmp(argv[i], "--volume") == 0 && i + 1 < argc) {
            const char *v = argv[++i];
            char *end = NULL;
            long vv = strtol(v, &end, 10);
            if (end == v || *end != '\0' || vv < 0 || vv > 100) {
                fprintf(stderr, "markee %s: --volume must be an integer 0..100 (got '%s')\n", cmd, v);
                return 1;
            }
            volume = (int)vv;
        } else if (strcmp(argv[i], "--format") == 0 && i + 1 < argc) {
            format = argv[++i];
        } else if (strcmp(argv[i], "--city") == 0 && i + 1 < argc) {
            city = argv[++i];
        } else if (strcmp(argv[i], "--units") == 0 && i + 1 < argc) {
            units = argv[++i];
        } else if (strcmp(argv[i], "--24h") == 0 || strcmp(argv[i], "--12h") == 0) {
            clock_24h = strcmp(argv[i], "--24h") == 0;
        } else if (strcmp(argv[i], "--lat") == 0 && i + 1 < argc) {
            lat = argv[++i];
        } else if (strcmp(argv[i], "--lon") == 0 && i + 1 < argc) {
            lon = argv[++i];
        } else if (strcmp(argv[i], "--targets") == 0 && i + 1 < argc) {
            targets = argv[++i];
        } else if (strcmp(argv[i], "--ics") == 0 && i + 1 < argc) {
            ics = argv[++i];
        } else if (strcmp(argv[i], "--repo") == 0 && i + 1 < argc) {
            repo = argv[++i];
        } else if (strcmp(argv[i], "--github") == 0 && i + 1 < argc) {
            github = argv[++i];
        } else if (strcmp(argv[i], "--pr") == 0 && i + 1 < argc) {
            pr_num = argv[++i];
        } else if (strcmp(argv[i], "--path") == 0 && i + 1 < argc) {
            log_path = argv[++i];
        } else if (strcmp(argv[i], "--match") == 0 && i + 1 < argc) {
            log_match = argv[++i];
        } else if (strcmp(argv[i], "--transition") == 0 && i + 1 < argc) {
            transition = argv[++i];
        } else if (strcmp(argv[i], "--transition-ms") == 0 && i + 1 < argc) {
            const char *v = argv[++i];
            char *end = NULL;
            long ms = strtol(v, &end, 10);
            if (end == v || *end != '\0' || ms < 50 || ms > 5000) {
                fprintf(stderr, "markee %s: --transition-ms must be an integer from 50 to 5000 (got '%s')\n", cmd, v);
                return 1;
            }
            transition_ms = (int)ms;
        } else if (strcmp(argv[i], "--scroll") == 0) {
            scroll = true;
        } else if (strcmp(argv[i], "--no-bar") == 0) {
            has_bar = false;
        } else if ((argv[i][0] != '-' || strcmp(argv[i], "-") == 0) && !positional) {
            positional = argv[i];
        } else {
            fprintf(stderr, "Unknown option for 'markee %s': %s\n", cmd, argv[i]);
            return 1;
        }
    }
    if (transition_ms && !transition) {
        fprintf(stderr, "markee %s: --transition-ms needs --transition\n", cmd);
        return 1;
    }

    if (strcmp(cmd, "discover") == 0) {
        MarkeeMdnsService svcs[MARKEE_MDNS_MAX_RESULTS];
        size_t n = mdns_discover(svcs, MARKEE_MDNS_MAX_RESULTS, discover_timeout_ms);
        if (json_output) {
            putchar('[');
            for (size_t i = 0; i < n; i++) {
                char en[160], eh[260], eip[128];
                json_escape(svcs[i].name, en, sizeof(en));
                json_escape(svcs[i].host, eh, sizeof(eh));
                json_escape(svcs[i].ip, eip, sizeof(eip));
                printf("%s{\"name\":\"%s\",\"host\":\"%s\",\"ip\":\"%s\",\"port\":%u,"
                       "\"width\":%d,\"height\":%d,\"auth\":%s}",
                       i > 0 ? "," : "",
                       en, eh, eip, (unsigned)svcs[i].port,
                       svcs[i].width, svcs[i].height,
                       svcs[i].auth_required ? "true" : "false");
            }
            printf("]\n");
            return n > 0 ? 0 : 1;
        }
        if (n == 0) {
            fprintf(stderr, "No markee displays found on the local network.\n");
            return 1;
        }
        for (size_t i = 0; i < n; i++) {
            const char *addr = svcs[i].ip[0] ? svcs[i].ip : svcs[i].host;
            if (svcs[i].width > 0 && svcs[i].height > 0) {
                printf("%-24s  %s:%u  %dx%d  auth=%s\n",
                       svcs[i].name[0] ? svcs[i].name : "markee",
                       addr, (unsigned)svcs[i].port,
                       svcs[i].width, svcs[i].height,
                       svcs[i].auth_required ? "yes" : "no");
            } else {
                printf("%-24s  %s:%u  auth=%s\n",
                       svcs[i].name[0] ? svcs[i].name : "markee",
                       addr, (unsigned)svcs[i].port,
                       svcs[i].auth_required ? "yes" : "no");
            }
        }
        return 0;
    }

    char discovered_host[128] = {0};
    char discovered_port[8] = {0};
    if (use_discover || strcasecmp(host, "auto") == 0 || strcasecmp(host, "discover") == 0) {
        MarkeeMdnsService svcs[MARKEE_MDNS_MAX_RESULTS];
        size_t idx = SIZE_MAX;
        (void)mdns_discover_until(svcs, MARKEE_MDNS_MAX_RESULTS, discover_timeout_ms,
                                  discover_match, (void *)discover_filter, &idx);
        const MarkeeMdnsService *picked = (idx != SIZE_MAX) ? &svcs[idx] : NULL;
        if (!picked) {
            if (discover_filter && *discover_filter) {
                fprintf(stderr, "markee: no mDNS display matching '%s' found on LAN\n", discover_filter);
            } else {
                fprintf(stderr, "markee: no mDNS markee display found on LAN\n");
            }
            return 1;
        }
        snprintf(discovered_host, sizeof(discovered_host), "%s",
                 picked->ip[0] ? picked->ip : picked->host);
        snprintf(discovered_port, sizeof(discovered_port), "%u", (unsigned)picked->port);
        host = discovered_host;
        port = discovered_port;
    }

    if (strcmp(cmd, "info") == 0) {
        return http_call(host, port, token, "GET", "/info", NULL, NULL, 0);
    }
    if (strcmp(cmd, "clear") == 0) {
        return http_call(host, port, token, "POST", "/clear", NULL, NULL, 0);
    }
    if (strcmp(cmd, "demo") == 0) {
        bool enable = true;
        if (positional) {
            if (strcasecmp(positional, "off") == 0 || strcasecmp(positional, "stop") == 0) {
                enable = false;
            } else if (strcasecmp(positional, "on") != 0 && strcasecmp(positional, "start") != 0) {
                fprintf(stderr, "Usage: markee demo [on|off]\n");
                return 1;
            }
        }
        return http_call(host, port, token, "POST", enable ? "/demo?enabled=1" : "/demo?enabled=0",
                         NULL, NULL, 0);
    }
    if (strcmp(cmd, "run") == 0) {
        if (!positional) return http_call(host, port, token, "GET", "/run", NULL, NULL, 0);
        char path[1024], enc[512];
        url_enc(positional, enc, sizeof(enc));
        int n = snprintf(path, sizeof(path), "/run?app=%s", enc);
        if (city && n > 0 && (size_t)n < sizeof(path)) {
            url_enc(city, enc, sizeof(enc));
            n += snprintf(path + n, sizeof(path) - (size_t)n, "&city=%s", enc);
        }
        if (units && n > 0 && (size_t)n < sizeof(path)) {
            url_enc(units, enc, sizeof(enc));
            n += snprintf(path + n, sizeof(path) - (size_t)n, "&units=%s", enc);
        }
        if (clock_24h >= 0 && n > 0 && (size_t)n < sizeof(path)) {
            n += snprintf(path + n, sizeof(path) - (size_t)n, "&24h=%d", clock_24h);
        }
        if (lat && n > 0 && (size_t)n < sizeof(path)) {
            url_enc(lat, enc, sizeof(enc));
            n += snprintf(path + n, sizeof(path) - (size_t)n, "&lat=%s", enc);
        }
        if (lon && n > 0 && (size_t)n < sizeof(path)) {
            url_enc(lon, enc, sizeof(enc));
            n += snprintf(path + n, sizeof(path) - (size_t)n, "&lon=%s", enc);
        }
        const struct { const char *k; const char *v; } extra[] = {
            {"targets", targets}, {"ics", ics}, {"repo", repo}, {"github", github},
            {"pr", pr_num}, {"path", log_path}, {"match", log_match},
        };
        for (size_t ei = 0; ei < sizeof(extra) / sizeof(extra[0]); ei++) {
            if (extra[ei].v && n > 0 && (size_t)n < sizeof(path)) {
                url_enc(extra[ei].v, enc, sizeof(enc));
                n += snprintf(path + n, sizeof(path) - (size_t)n, "&%s=%s", extra[ei].k, enc);
            }
        }
        if (n < 0 || (size_t)n >= sizeof(path)) {
            fprintf(stderr, "markee run: arguments too long\n");
            return 1;
        }
        return http_call(host, port, token, "POST", path, NULL, NULL, 0);
    }
    if (strcmp(cmd, "alert") == 0) {
        const char *snd = positional ? positional : (sound ? sound : "ding");
        char enc[64], path[128];
        url_enc(snd, enc, sizeof(enc));
        snprintf(path, sizeof(path), "/alert/%s?volume=%d", enc, volume);
        return http_call(host, port, token, "POST", path, NULL, NULL, 0);
    }
    if (strcmp(cmd, "clock") == 0) {
        char ec[64], eb[64], ef[32], efmt[32], json[512];
        json_escape(color, ec, sizeof(ec));
        json_escape(bg, eb, sizeof(eb));
        json_escape(font, ef, sizeof(ef));
        json_escape(format, efmt, sizeof(efmt));
        snprintf(json, sizeof(json),
                 "[{\"op\":\"clear\",\"color\":\"%s\"},"
                 "{\"op\":\"clock\",\"color\":\"%s\",\"font\":\"%s\",\"format\":\"%s\"}]",
                 eb, ec, ef, efmt);
        return http_call(host, port, token, "POST", "/draw", "application/json", json, strlen(json));
    }
    if (strcmp(cmd, "timer") == 0) {
        double secs = 0.0;
        if (!positional || !cli_parse_duration_sec(positional, &secs)) {
            fprintf(stderr, "Usage: markee timer <duration> (e.g. 25m, 90s, 1h30m)\n");
            return 1;
        }
        char ec[64], eb[64], ef[32], es[64], json[640];
        json_escape(color, ec, sizeof(ec));
        json_escape(bg, eb, sizeof(eb));
        json_escape(font, ef, sizeof(ef));
        if (sound) {
            json_escape(sound, es, sizeof(es));
            snprintf(json, sizeof(json),
                     "[{\"op\":\"clear\",\"color\":\"%s\"},"
                     "{\"op\":\"countdown\",\"seconds\":%.2f,\"color\":\"%s\",\"font\":\"%s\","
                     "\"bar\":%s,\"sound\":\"%s\"}]",
                     eb, secs, ec, ef, has_bar ? "true" : "false", es);
        } else {
            snprintf(json, sizeof(json),
                     "[{\"op\":\"clear\",\"color\":\"%s\"},"
                     "{\"op\":\"countdown\",\"seconds\":%.2f,\"color\":\"%s\",\"font\":\"%s\","
                     "\"bar\":%s}]",
                     eb, secs, ec, ef, has_bar ? "true" : "false");
        }
        return http_call(host, port, token, "POST", "/draw", "application/json", json, strlen(json));
    }
    if (strcmp(cmd, "say") == 0 || strcmp(cmd, "notify") == 0) {
        if (!positional) {
            fprintf(stderr, "Usage: markee %s <text> [--color C] [--bg C] [--ttl S] [--sound S]\n", cmd);
            return 1;
        }
        char et[512], ec[64], eb[64], ef[32], json[1400];
        json_escape(positional, et, sizeof(et));
        json_escape(color, ec, sizeof(ec));
        json_escape(bg, eb, sizeof(eb));
        json_escape(font, ef, sizeof(ef));
        if (strcmp(cmd, "notify") == 0) {
            char ebdr[64] = {0}, esnd[64] = {0};
            if (label && *label) {
                char combined[512];
                snprintf(combined, sizeof(combined), "%.63s: %.400s", label, positional);
                json_escape(combined, et, sizeof(et));
            }
            if (border) json_escape(border, ebdr, sizeof(ebdr));
            if (sound) json_escape(sound, esnd, sizeof(esnd));
            snprintf(json, sizeof(json),
                     "{\"text\":\"%s\",\"color\":\"%s\",\"bg\":\"%s\",\"font\":\"%s\","
                     "\"ttl\":%.2f%s%s%s%s%s%s}",
                     et, ec, eb, ef, ttl,
                     border ? ",\"border\":\"" : "", border ? ebdr : "", border ? "\"" : "",
                     sound ? ",\"sound\":\"" : "", sound ? esnd : "", sound ? "\"" : "");
            return http_call(host, port, token, "POST", "/notify",
                             "application/json", json, strlen(json));
        }
        char espeed[32] = "";
        if (speed_set) snprintf(espeed, sizeof(espeed), ",\"speed\":%.2f", speed);
        if (label && *label) {
            char elbl[160];
            json_escape(label, elbl, sizeof(elbl));
            snprintf(json, sizeof(json),
                     "[{\"op\":\"clear\",\"color\":\"%s\"},"
                     "{\"op\":\"text\",\"y\":1,\"text\":\"%s\",\"color\":\"#8899aa\",\"font\":\"3x5\","
                     "\"align\":\"center\"},"
                     "{\"op\":\"text\",\"y\":8,\"text\":\"%s\",\"color\":\"%s\",\"font\":\"%s\","
                     "\"align\":\"center\",\"scroll\":%s%s}]",
                     eb, elbl, et, ec, ef, scroll ? "true" : "false", espeed);
        } else {
            snprintf(json, sizeof(json),
                     "[{\"op\":\"clear\",\"color\":\"%s\"},"
                     "{\"op\":\"text\",\"y\":4,\"text\":\"%s\",\"color\":\"%s\",\"font\":\"%s\","
                     "\"align\":\"center\",\"scroll\":%s%s}]",
                     eb, et, ec, ef, scroll ? "true" : "false", espeed);
        }
        char path[128];
        build_draw_path(path, sizeof(path), transition, transition_ms);
        int r = http_call(host, port, token, "POST", path, "application/json", json, strlen(json));
        if (r == 0 && sound) {
            char enc[64], apath[128];
            url_enc(sound, enc, sizeof(enc));
            snprintf(apath, sizeof(apath), "/alert/%s?volume=%d", enc, volume);
            r = http_call(host, port, token, "POST", apath, NULL, NULL, 0);
        }
        return r;
    }
    if (strcmp(cmd, "draw") == 0) {
        /* Ops come inline ('[...]' / '{...}'), from a file, or from stdin ("-" or no argument). */
        const char *src = positional ? positional : "-";
        if (!positional && isatty(STDIN_FILENO)) {
            fprintf(stderr, "Usage: markee draw [ops.json|-|'[...]'] [--transition T [--transition-ms MS]]\n"
                            "       cat ops.json | markee draw\n"
                            "  Sends a /draw JSON op list (see docs/API.md) to the running display.\n");
            return 1;
        }
        uint8_t *body = NULL;
        size_t len = 0;
        if (src[0] == '[' || src[0] == '{') {
            len = strlen(src);
            body = malloc(len);
            if (!body) return 1;
            memcpy(body, src, len);
        } else if (!read_input(src, MARKEE_MAX_BODY_BYTES, &body, &len)) {
            return 1;
        }
        char path[128];
        build_draw_path(path, sizeof(path), transition, transition_ms);
        int r = http_call(host, port, token, "POST", path, "application/json", body, len);
        free(body);
        return r;
    }
    if (strcmp(cmd, "gif") == 0) {
        if (!positional) {
            fprintf(stderr, "Usage: markee gif <file.gif> [--fill C] [--fit crop|contain|stretch] [--speed S] [--loop N]\n");
            return 1;
        }
        uint8_t *buf = NULL;
        size_t sz = 0;
        if (!read_input(positional, MARKEE_MAX_BODY_BYTES, &buf, &sz)) return 1;

        char efill[64], efit[32], path[256];
        url_enc(fill, efill, sizeof(efill));
        url_enc(fit, efit, sizeof(efit));
        if (loop >= 0) {
            snprintf(path, sizeof(path), "/animate?fill=%s&fit=%s&speed=%.2f&loop=%d",
                     efill, efit, speed, loop);
        } else {
            snprintf(path, sizeof(path), "/animate?fill=%s&fit=%s&speed=%.2f",
                     efill, efit, speed);
        }
        int r = http_call(host, port, token, "POST", path, "image/gif", buf, sz);
        free(buf);
        return r;
    }

    return 1;
}
