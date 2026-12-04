#ifndef MARKEE_APPQ_H
#define MARKEE_APPQ_H

#include <stdbool.h>
#include <stddef.h>

/* A thread-safe queue of actions for the main (window) thread.
 *
 * The HTTP server threads, the control socket and the Linux tray icon run off the main thread,
 * but window state (layout, pixel shape, case theme, focus) belongs to it. They post actions
 * here; the main loop runs them between frames with appq_drain(). appq_call() waits for the
 * main thread's result, so a client can be told whether its action worked. */

typedef enum {
    APPQ_URL,      /* str: a markee:// URL to dispatch */
    APPQ_COMMAND,  /* cmd/arg: a MarkeeCommand (keyboard-shortcut action) */
    APPQ_RAISE,    /* bring the window to the front */
    APPQ_QUIT      /* close markee */
} AppqKind;

typedef struct {
    AppqKind kind;
    int cmd;
    int arg;
    const char *str;  /* NULL unless the kind takes a string */
} AppqAction;

typedef struct MarkeeAppQueue MarkeeAppQueue;

/* Runs one action on the main thread. Return false and fill err to report a failure. */
typedef bool (*appq_handler)(const AppqAction *action, char *err, size_t err_size, void *user);

MarkeeAppQueue *appq_create(void);
/* Wake every waiter with an error and refuse new actions (call before the main loop stops). */
void appq_close(MarkeeAppQueue *q);
void appq_destroy(MarkeeAppQueue *q);

/* Queue an action without waiting. False if the queue is closed, full or out of memory. */
bool appq_post(MarkeeAppQueue *q, const AppqAction *action);

/* Queue an action and wait up to timeout_ms for the main thread to run it. Returns the
 * handler's result; false with err set on timeout, a closed queue or a full queue. */
bool appq_call(MarkeeAppQueue *q, const AppqAction *action, int timeout_ms,
               char *err, size_t err_size);

/* Run every queued action on the calling (main) thread. Returns how many ran. */
int appq_drain(MarkeeAppQueue *q, appq_handler handler, void *user);

#endif /* MARKEE_APPQ_H */
