#ifndef MARKEE_ACTIVITY_H
#define MARKEE_ACTIVITY_H

#include <stdbool.h>
#include <stdint.h>

typedef struct MarkeeActivity MarkeeActivity;

/* Custom pulse callback used by unit tests (and internally by the OS backend). */
typedef void (*MarkeeActivityPulseFn)(void *userdata);

/* Default minimum seconds between consecutive OS screensaver/activity pulses. */
#define MARKEE_ACTIVITY_DEFAULT_COOLDOWN_SEC 5.0

/* Create an OS user-activity notifier that resets the system screensaver/idle timer
 * on demand from a background worker thread (never blocks the 60 Hz render loop).
 * When enabled is false, no worker thread or OS connections are created. */
MarkeeActivity *activity_create(bool enabled);

/* Create an activity notifier with custom cooldown and pulse callback (for tests). */
MarkeeActivity *activity_create_custom(bool enabled, double cooldown_sec,
                                       MarkeeActivityPulseFn fn, void *userdata);

/* Stop the worker thread and release any OS handles. Safe to pass NULL. */
void activity_destroy(MarkeeActivity *act);

/* Report that a new draw-type event occurred at monotonic timestamp now_sec.
 * Non-blocking; pulses immediately if at least cooldown_sec has elapsed since the
 * last pulse (or on the first call), and coalesces bursts within the cooldown window. */
void activity_ping(MarkeeActivity *act, double now_sec);

/* Query state (mainly for diagnostics and tests). */
bool activity_is_enabled(const MarkeeActivity *act);
uint64_t activity_pulse_count(const MarkeeActivity *act);

#endif /* MARKEE_ACTIVITY_H */
