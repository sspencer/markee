#ifndef MARKEE_IPC_H
#define MARKEE_IPC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Per-user local control socket.
 *
 * Each running markee also serves its HTTP API on a Unix domain socket, named after its TCP
 * port so several instances can coexist: $XDG_RUNTIME_DIR/markee-<port>.sock, or
 * ${TMPDIR:-/tmp}/markee-<uid>-<port>.sock when XDG_RUNTIME_DIR is unset. The socket is
 * created mode 0600, so only the user who started markee can connect, and requests on it skip
 * the --token check. The CLI uses it for loopback targets; a second "markee" launch uses it to
 * find the first one (single instance) and to hand over markee:// links. */

/* Build the socket path for port. False if it does not fit in sockaddr_un. */
bool ipc_socket_path(uint16_t port, char *out, size_t out_size);

/* Connect to a listening control socket. Returns the fd, or -1. */
int ipc_connect(const char *path);

typedef enum {
    IPC_LISTEN_OK,          /* *out_fd is a listening socket */
    IPC_LISTEN_IN_USE,      /* another markee answers on path */
    IPC_LISTEN_ERROR        /* could not create the socket (the reason is printed) */
} IpcListenResult;

/* Listen on path: take a systemd-activated socket (LISTEN_FDS) if one was passed (path is then
 * rewritten to that socket's own path), else remove a stale socket file left by a crashed
 * instance and bind a fresh one. *out_owned says whether markee created the file (and should
 * unlink it on exit). */
IpcListenResult ipc_listen(char *path, size_t path_size, int *out_fd, bool *out_owned);

/* Send one HTTP request over the control socket and read the reply. Returns the HTTP status
 * (0 on a connection or protocol failure); the response body goes to body_out (may be NULL). */
int ipc_request(const char *path, const char *method, const char *target,
                const char *content_type, const void *body, size_t body_len,
                char *body_out, size_t body_out_size);

#endif /* MARKEE_IPC_H */
