#define _POSIX_C_SOURCE 200809L

#include "log.h"

#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>

static _Atomic bool g_debug_enabled = false;

void markee_log_set_debug(bool enabled) {
    atomic_store_explicit(&g_debug_enabled, enabled, memory_order_relaxed);
}

bool markee_log_is_debug(void) {
    return atomic_load_explicit(&g_debug_enabled, memory_order_relaxed);
}

void markee_log_debug(const char *tag, const char *fmt, ...) {
    if (!markee_log_is_debug() || !fmt) return;
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    fprintf(stderr, "[debug][%s] %s\n", tag ? tag : "markee", buf);
    fflush(stderr);
}
