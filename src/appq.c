#define _POSIX_C_SOURCE 200809L

#include "appq.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define APPQ_MAX_PENDING 64

/* macOS has no pthread_condattr_setclock(), so its waits use the realtime clock. */
#if defined(__APPLE__)
#define APPQ_CLOCK CLOCK_REALTIME
#else
#define APPQ_CLOCK CLOCK_MONOTONIC
#endif

typedef struct AppqItem {
    struct AppqItem *next;
    AppqKind kind;
    int cmd;
    int arg;
    char *str;
    bool waiting;    /* appq_call() is blocked on this item and frees it */
    bool done;
    bool result;
    char err[256];
} AppqItem;

struct MarkeeAppQueue {
    pthread_mutex_t lock;
    pthread_cond_t cond;
    AppqItem *head;
    AppqItem *tail;
    int pending;
    bool closed;
};

static void item_free(AppqItem *it) {
    if (!it) return;
    free(it->str);
    free(it);
}

static void set_err(char *err, size_t err_size, const char *msg) {
    if (err && err_size > 0) snprintf(err, err_size, "%s", msg);
}

MarkeeAppQueue *appq_create(void) {
    MarkeeAppQueue *q = calloc(1, sizeof(*q));
    if (!q) return NULL;
    if (pthread_mutex_init(&q->lock, NULL) != 0) {
        free(q);
        return NULL;
    }
    pthread_condattr_t attr;
    pthread_condattr_init(&attr);
#if !defined(__APPLE__)
    pthread_condattr_setclock(&attr, APPQ_CLOCK);
#endif
    int rc = pthread_cond_init(&q->cond, &attr);
    pthread_condattr_destroy(&attr);
    if (rc != 0) {
        pthread_mutex_destroy(&q->lock);
        free(q);
        return NULL;
    }
    return q;
}

void appq_close(MarkeeAppQueue *q) {
    if (!q) return;
    pthread_mutex_lock(&q->lock);
    q->closed = true;
    /* Fail everything still queued: waiters get an error, fire-and-forget items are dropped. */
    AppqItem *it = q->head;
    q->head = q->tail = NULL;
    q->pending = 0;
    while (it) {
        AppqItem *next = it->next;
        if (it->waiting) {
            it->done = true;
            it->result = false;
            snprintf(it->err, sizeof(it->err), "markee is shutting down");
        } else {
            item_free(it);
        }
        it = next;
    }
    pthread_cond_broadcast(&q->cond);
    pthread_mutex_unlock(&q->lock);
}

void appq_destroy(MarkeeAppQueue *q) {
    if (!q) return;
    appq_close(q);
    pthread_cond_destroy(&q->cond);
    pthread_mutex_destroy(&q->lock);
    free(q);
}

static AppqItem *item_new(const AppqAction *a) {
    AppqItem *it = calloc(1, sizeof(*it));
    if (!it) return NULL;
    it->kind = a->kind;
    it->cmd = a->cmd;
    it->arg = a->arg;
    if (a->str) {
        it->str = strdup(a->str);
        if (!it->str) {
            free(it);
            return NULL;
        }
    }
    return it;
}

/* Caller holds q->lock. */
static bool enqueue_locked(MarkeeAppQueue *q, AppqItem *it, char *err, size_t err_size) {
    if (q->closed) {
        set_err(err, err_size, "markee is shutting down");
        return false;
    }
    if (q->pending >= APPQ_MAX_PENDING) {
        set_err(err, err_size, "too many pending actions");
        return false;
    }
    if (q->tail) q->tail->next = it;
    else q->head = it;
    q->tail = it;
    q->pending++;
    return true;
}

bool appq_post(MarkeeAppQueue *q, const AppqAction *action) {
    if (!q || !action) return false;
    AppqItem *it = item_new(action);
    if (!it) return false;
    pthread_mutex_lock(&q->lock);
    bool ok = enqueue_locked(q, it, NULL, 0);
    pthread_mutex_unlock(&q->lock);
    if (!ok) item_free(it);
    return ok;
}

bool appq_call(MarkeeAppQueue *q, const AppqAction *action, int timeout_ms,
               char *err, size_t err_size) {
    if (!q || !action) {
        set_err(err, err_size, "no action queue");
        return false;
    }
    AppqItem *it = item_new(action);
    if (!it) {
        set_err(err, err_size, "out of memory");
        return false;
    }
    it->waiting = true;

    struct timespec deadline;
    clock_gettime(APPQ_CLOCK, &deadline);
    deadline.tv_sec += timeout_ms / 1000;
    deadline.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (deadline.tv_nsec >= 1000000000L) {
        deadline.tv_sec++;
        deadline.tv_nsec -= 1000000000L;
    }

    pthread_mutex_lock(&q->lock);
    if (!enqueue_locked(q, it, err, err_size)) {
        pthread_mutex_unlock(&q->lock);
        item_free(it);
        return false;
    }
    int rc = 0;
    while (!it->done && rc != ETIMEDOUT) {
        rc = pthread_cond_timedwait(&q->cond, &q->lock, &deadline);
    }
    if (!it->done) {
        /* Timed out. If the item is still queued, unlink it; if the main thread already took
         * it, hand ownership over (it frees items nobody waits for). */
        AppqItem **pp = &q->head;
        AppqItem *prev = NULL;
        bool unlinked = false;
        while (*pp) {
            if (*pp == it) {
                *pp = it->next;
                if (q->tail == it) q->tail = prev;
                q->pending--;
                unlinked = true;
                break;
            }
            prev = *pp;
            pp = &(*pp)->next;
        }
        if (unlinked) {
            pthread_mutex_unlock(&q->lock);
            item_free(it);
        } else {
            it->waiting = false;
            pthread_mutex_unlock(&q->lock);
        }
        set_err(err, err_size, "timed out waiting for the markee window");
        return false;
    }
    bool result = it->result;
    if (!result) set_err(err, err_size, it->err[0] ? it->err : "action failed");
    pthread_mutex_unlock(&q->lock);
    item_free(it);
    return result;
}

int appq_drain(MarkeeAppQueue *q, appq_handler handler, void *user) {
    if (!q || !handler) return 0;
    int ran = 0;
    for (;;) {
        pthread_mutex_lock(&q->lock);
        AppqItem *it = q->head;
        if (it) {
            q->head = it->next;
            if (!q->head) q->tail = NULL;
            q->pending--;
            it->next = NULL;
        }
        pthread_mutex_unlock(&q->lock);
        if (!it) break;

        AppqAction a = {.kind = it->kind, .cmd = it->cmd, .arg = it->arg, .str = it->str};
        char err[256] = {0};
        bool ok = handler(&a, err, sizeof(err), user);
        ran++;

        pthread_mutex_lock(&q->lock);
        if (it->waiting) {
            it->result = ok;
            snprintf(it->err, sizeof(it->err), "%s", err);
            it->done = true;
            pthread_cond_broadcast(&q->cond);
            pthread_mutex_unlock(&q->lock);
        } else {
            pthread_mutex_unlock(&q->lock);
            item_free(it);
        }
    }
    return ran;
}
