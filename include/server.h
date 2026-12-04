#ifndef MARKEE_SERVER_H
#define MARKEE_SERVER_H

#include <stdbool.h>
#include <stdint.h>

#include "appq.h"
#include "audio.h"
#include "display.h"

typedef struct MarkeeServer MarkeeServer;

/* Start the embedded HTTP/TCP socket server on host:port (port 0 picks an ephemeral port).
 * Returns NULL on failure. */
MarkeeServer *server_start(MarkeeDisplay *disp, const char *host, uint16_t port);

/* Same as server_start(), also attaching an optional alert audio engine and Bearer token
 * (either may be NULL) before accepting connections. */
MarkeeServer *server_start_ex(MarkeeDisplay *disp, MarkeeAudio *audio,
                              const char *host, uint16_t port,
                              const char *auth_token);

/* Configure an optional Bearer API token (NULL or "" disables authentication). */
void server_set_token(MarkeeServer *srv, const char *token);

/* Return the actual bound TCP port (useful when port=0 was passed). */
uint16_t server_get_port(const MarkeeServer *srv);

/* Also serve the API on a listening local control socket (see ipc.h). Its clients skip the
 * token and Origin checks. When owned, server_stop() unlinks path. Call once, after start. */
bool server_attach_local_socket(MarkeeServer *srv, int fd, const char *path, bool owned);

/* Route window actions (POST /window/raise, POST /url) to the main thread through q. Without a
 * queue those endpoints answer 503. Set before clients connect. */
void server_set_app_queue(MarkeeServer *srv, MarkeeAppQueue *q);

/* Gracefully stop the server and release resources. */
void server_stop(MarkeeServer *srv);

/* In-memory HTTP request parser entry point for fuzz testing (no socket I/O). */
bool server_fuzz_parse_http(const uint8_t *data, size_t len);

#endif /* MARKEE_SERVER_H */
