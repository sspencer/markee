#ifndef MARKEE_URL_H
#define MARKEE_URL_H

#include <stdbool.h>
#include <stddef.h>

#include "audio.h"
#include "display.h"
#include "draw.h"
#include "renderer.h"

/* Runtime handles that markee:// URL actions can operate on in-process. */
typedef struct {
    MarkeeDisplay *display;
    MarkeeAudio *audio;
    MarkeeLayout *layout;    /* optional (NULL in headless/tests) */
    MarkeeColor *mono_color; /* optional default tint color for monochrome=on */
} MarkeeUrlTarget;

/* Parse and execute a markee:// URL directly against target (no HTTP round-trip).
 * Supported hosts: say, notify, clear, alert, clock, timer, demo, brightness,
 * shape, case, monochrome, draw.
 * Returns true on success; on error writes a reason into err_buf (if non-NULL). */
bool markee_url_dispatch(const char *url, const MarkeeUrlTarget *target,
                         char *err_buf, size_t err_size);

#endif /* MARKEE_URL_H */
