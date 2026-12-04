#define _POSIX_C_SOURCE 200809L

#include "ipc.h"

#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#define SD_LISTEN_FDS_START 3

bool ipc_socket_path(uint16_t port, char *out, size_t out_size) {
    if (!out || out_size == 0) return false;
    struct sockaddr_un probe;
    size_t max = sizeof(probe.sun_path);
    if (out_size > max) out_size = max;

    const char *xdg = getenv("XDG_RUNTIME_DIR");
    int n;
    if (xdg && *xdg == '/') {
        n = snprintf(out, out_size, "%s/markee-%u.sock", xdg, (unsigned)port);
    } else {
        const char *tmp = getenv("TMPDIR");
        if (!tmp || *tmp != '/') tmp = "/tmp";
        size_t tl = strlen(tmp);
        const char *slash = (tl > 0 && tmp[tl - 1] == '/') ? "" : "/";
        n = snprintf(out, out_size, "%s%smarkee-%u-%u.sock", tmp, slash,
                     (unsigned)getuid(), (unsigned)port);
    }
    return n > 0 && (size_t)n < out_size;
}

static bool fill_addr(const char *path, struct sockaddr_un *addr) {
    if (!path || !*path) return false;
    memset(addr, 0, sizeof(*addr));
    addr->sun_family = AF_UNIX;
    size_t len = strlen(path);
    if (len >= sizeof(addr->sun_path)) return false;
    memcpy(addr->sun_path, path, len + 1);
    return true;
}

int ipc_connect(const char *path) {
    struct sockaddr_un addr;
    if (!fill_addr(path, &addr)) return -1;
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct timeval tv = {.tv_sec = 5, .tv_usec = 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

/* sd_listen_fds(3) without libsystemd: the first passed fd, if it is a Unix stream socket.
 * Its bound path goes to path_out. */
static int take_activated_fd(char *path_out, size_t path_out_size) {
    const char *pid_s = getenv("LISTEN_PID");
    const char *fds_s = getenv("LISTEN_FDS");
    if (!pid_s || !fds_s) return -1;
    long pid = strtol(pid_s, NULL, 10);
    long nfds = strtol(fds_s, NULL, 10);
    if (pid != (long)getpid() || nfds < 1) return -1;
    unsetenv("LISTEN_PID");
    unsetenv("LISTEN_FDS");
    unsetenv("LISTEN_FDNAMES");

    int fd = SD_LISTEN_FDS_START;
    struct sockaddr_un addr;
    socklen_t alen = sizeof(addr);
    int type = 0;
    socklen_t tlen = sizeof(type);
    if (getsockname(fd, (struct sockaddr *)&addr, &alen) != 0 || addr.sun_family != AF_UNIX ||
        getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &tlen) != 0 || type != SOCK_STREAM) {
        fprintf(stderr, "Warning: ignoring systemd socket: not a Unix stream socket\n");
        return -1;
    }
    int flags = fcntl(fd, F_GETFD);
    if (flags >= 0) fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
    if (path_out && path_out_size > 0) {
        size_t max = alen > offsetof(struct sockaddr_un, sun_path)
                         ? (size_t)alen - offsetof(struct sockaddr_un, sun_path)
                         : 0;
        size_t n = strnlen(addr.sun_path, max);
        if (n >= path_out_size) n = path_out_size - 1;
        memcpy(path_out, addr.sun_path, n);
        path_out[n] = '\0';
    }
    return fd;
}

IpcListenResult ipc_listen(char *path, size_t path_size, int *out_fd, bool *out_owned) {
    if (!path || !out_fd || !out_owned) return IPC_LISTEN_ERROR;
    *out_fd = -1;
    *out_owned = false;

    char act_path[sizeof(((struct sockaddr_un *)0)->sun_path)] = {0};
    int act = take_activated_fd(act_path, sizeof(act_path));
    if (act >= 0) {
        if (act_path[0] && strcmp(act_path, path) != 0) {
            fprintf(stderr, "Warning: systemd passed socket %s, but clients look for %s "
                            "(check the port in markee.socket)\n", act_path, path);
        }
        if (act_path[0]) snprintf(path, path_size, "%s", act_path);
        *out_fd = act;
        return IPC_LISTEN_OK;
    }

    struct sockaddr_un addr;
    if (!fill_addr(path, &addr)) {
        fprintf(stderr, "Warning: control socket path too long: %s\n", path ? path : "(null)");
        return IPC_LISTEN_ERROR;
    }

    /* A live instance answers connect(); a crashed one leaves a file that refuses. */
    int probe = ipc_connect(path);
    if (probe >= 0) {
        close(probe);
        return IPC_LISTEN_IN_USE;
    }
    struct stat st;
    if (lstat(path, &st) == 0) {
        if (!S_ISSOCK(st.st_mode)) {
            fprintf(stderr, "Warning: %s exists and is not a socket; not replacing it\n", path);
            return IPC_LISTEN_ERROR;
        }
        unlink(path);
    }

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        fprintf(stderr, "Warning: control socket: %s\n", strerror(errno));
        return IPC_LISTEN_ERROR;
    }
    int flags = fcntl(fd, F_GETFD);
    if (flags >= 0) fcntl(fd, F_SETFD, flags | FD_CLOEXEC);

    mode_t old_mask = umask(0077);  /* create the socket file 0600 */
    int rc = bind(fd, (struct sockaddr *)&addr, sizeof(addr));
    int bind_errno = errno;
    umask(old_mask);
    if (rc != 0 || listen(fd, 16) != 0) {
        fprintf(stderr, "Warning: control socket %s: %s\n", path, strerror(rc != 0 ? bind_errno : errno));
        close(fd);
        return IPC_LISTEN_ERROR;
    }
    *out_fd = fd;
    *out_owned = true;
    return IPC_LISTEN_OK;
}

int ipc_request(const char *path, const char *method, const char *target,
                const char *content_type, const void *body, size_t body_len,
                char *body_out, size_t body_out_size) {
    if (body_out && body_out_size > 0) body_out[0] = '\0';
    int fd = ipc_connect(path);
    if (fd < 0) return 0;

    char hdr[1024];
    int hlen = snprintf(hdr, sizeof(hdr),
                        "%s %s HTTP/1.1\r\n"
                        "Host: localhost\r\n"
                        "Content-Type: %s\r\n"
                        "Content-Length: %zu\r\n"
                        "Connection: close\r\n"
                        "\r\n",
                        method, target, content_type ? content_type : "text/plain", body_len);
    if (hlen <= 0 || (size_t)hlen >= sizeof(hdr)) {
        close(fd);
        return 0;
    }
    const char *parts[2] = {hdr, (const char *)body};
    size_t lens[2] = {(size_t)hlen, body ? body_len : 0};
    for (int i = 0; i < 2; i++) {
        const char *p = parts[i];
        size_t rem = lens[i];
        while (rem > 0) {
            ssize_t n = send(fd, p, rem, 0);
            if (n <= 0) {
                close(fd);
                return 0;
            }
            p += n;
            rem -= (size_t)n;
        }
    }

    char resp[8192];
    size_t got = 0;
    while (got + 1 < sizeof(resp)) {
        ssize_t n = recv(fd, resp + got, sizeof(resp) - 1 - got, 0);
        if (n <= 0) break;
        got += (size_t)n;
    }
    resp[got] = '\0';
    close(fd);

    int status = 0;
    if (sscanf(resp, "HTTP/1.%*d %d", &status) != 1) return 0;
    const char *sep = strstr(resp, "\r\n\r\n");
    if (body_out && body_out_size > 0 && sep) {
        snprintf(body_out, body_out_size, "%s", sep + 4);
    }
    return status;
}
