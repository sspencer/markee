#ifndef MARKEE_LOG_H
#define MARKEE_LOG_H

#include <stdbool.h>

/* Enable or disable debug tracing on stderr (--log-debug or MARKEE_LOG=debug). */
void markee_log_set_debug(bool enabled);
bool markee_log_is_debug(void);

#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 2, 3)))
#endif
void markee_log_debug(const char *tag, const char *fmt, ...);

#endif /* MARKEE_LOG_H */
