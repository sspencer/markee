#define _POSIX_C_SOURCE 200809L

#include "display.h"

#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include "draw.h"
#include "png_codec.h"

static const uint8_t PNG_SIG[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};

/* --- sRGB <-> Linear Light BT.709 Monochrome Phosphor Filter --- */

static float srgb_u8_to_linear(uint8_t c) {
    float s = (float)c / 255.0f;
    if (s <= 0.04045f) return s / 12.92f;
    return powf((s + 0.055f) / 1.055f, 2.4f);
}

#define MARKEE_LIN_TO_SRGB_LUT_SIZE 4096

static float g_srgb_lut[256];
static uint8_t g_lin_to_srgb_lut[MARKEE_LIN_TO_SRGB_LUT_SIZE + 1];
static pthread_once_t g_lut_once = PTHREAD_ONCE_INIT;

static void init_srgb_lut(void) {
    for (int i = 0; i < 256; i++) {
        g_srgb_lut[i] = srgb_u8_to_linear((uint8_t)i);
    }
    for (int i = 0; i <= MARKEE_LIN_TO_SRGB_LUT_SIZE; i++) {
        float lin = (float)i / (float)MARKEE_LIN_TO_SRGB_LUT_SIZE;
        float s = (lin <= 0.0031308f) ? (12.92f * lin) : (1.055f * powf(lin, 1.0f / 2.4f) - 0.055f);
        int v = (int)lroundf(s * 255.0f);
        if (v < 0) v = 0;
        if (v > 255) v = 255;
        g_lin_to_srgb_lut[i] = (uint8_t)v;
    }
}

static uint8_t linear_to_srgb_u8(float lin) {
    if (lin <= 0.0f) return 0;
    if (lin >= 1.0f) return 255;
    if (lin <= 0.0031308f) {
        return (uint8_t)lroundf(12.92f * lin * 255.0f);
    }
    int idx = (int)(lin * (float)MARKEE_LIN_TO_SRGB_LUT_SIZE + 0.5f);
    if (idx > MARKEE_LIN_TO_SRGB_LUT_SIZE) idx = MARKEE_LIN_TO_SRGB_LUT_SIZE;
    return g_lin_to_srgb_lut[idx];
}

/* Transform a single 24-bit RGB pixel into a monochrome shade of (tr, tg, tb)
 * preserving true perceptual relative luminance (ITU-R BT.709 in linear light)
 * and constant tint chromaticity across all brightness levels. */
static void apply_monochrome_pixel(uint8_t in_r, uint8_t in_g, uint8_t in_b,
                                   float tint_r_lin, float tint_g_lin, float tint_b_lin,
                                   uint8_t *out_r, uint8_t *out_g, uint8_t *out_b) {
    float y_lin = 0.2126f * g_srgb_lut[in_r] +
                  0.7152f * g_srgb_lut[in_g] +
                  0.0722f * g_srgb_lut[in_b];
    *out_r = linear_to_srgb_u8(y_lin * tint_r_lin);
    *out_g = linear_to_srgb_u8(y_lin * tint_g_lin);
    *out_b = linear_to_srgb_u8(y_lin * tint_b_lin);
}

static void apply_monochrome_buffer(uint8_t *buf, size_t frame_bytes,
                                    uint8_t tr, uint8_t tg, uint8_t tb) {
    pthread_once(&g_lut_once, init_srgb_lut);
    float tr_lin = g_srgb_lut[tr];
    float tg_lin = g_srgb_lut[tg];
    float tb_lin = g_srgb_lut[tb];
    for (size_t i = 0; i < frame_bytes; i += 3) {
        apply_monochrome_pixel(buf[i + 0], buf[i + 1], buf[i + 2],
                               tr_lin, tg_lin, tb_lin,
                               &buf[i + 0], &buf[i + 1], &buf[i + 2]);
    }
}

static void stop_scroll_unlocked(MarkeeDisplay *disp) {
    disp->scroll.active = false;
    disp->scroll.has_start_time = false;
}

static void stop_widget_unlocked(MarkeeDisplay *disp) {
    disp->widget.type = MARKEE_WIDGET_NONE;
    disp->widget.has_start_time = false;
    disp->widget.done_fired = false;
}

void display_stop_gif_unlocked(MarkeeDisplay *disp) {
    if (!disp) return;
    for (size_t i = 0; i < disp->gif.count && i < MARKEE_MAX_GIF_LAYERS; i++) {
        gif_free(disp->gif.layers[i].gif);
        disp->gif.layers[i].gif = NULL;
    }
    memset(disp->gif.layers, 0, sizeof(disp->gif.layers));
    disp->gif.count = 0;
    disp->gif.active = false;
    disp->gif.paused = false;
    disp->gif.speed = 1.0;
    disp->gif.has_last_time = false;
    disp->gif.last_time = 0.0;
}

void display_stop_gif(MarkeeDisplay *disp) {
    if (!disp) return;
    pthread_mutex_lock(&disp->lock);
    display_stop_gif_unlocked(disp);
    pthread_mutex_unlock(&disp->lock);
}

bool display_parse_transition(const char *s, MarkeeTransitionType *out) {
    if (!s || !*s || !out) return false;
    if (strcasecmp(s, "none") == 0) { *out = MARKEE_TRANS_NONE; return true; }
    if (strcasecmp(s, "fade") == 0 || strcasecmp(s, "crossfade") == 0) { *out = MARKEE_TRANS_FADE; return true; }
    if (strcasecmp(s, "slide-left") == 0 || strcasecmp(s, "slide") == 0) { *out = MARKEE_TRANS_SLIDE_LEFT; return true; }
    if (strcasecmp(s, "slide-up") == 0) { *out = MARKEE_TRANS_SLIDE_UP; return true; }
    if (strcasecmp(s, "wipe") == 0 || strcasecmp(s, "wipe-right") == 0) { *out = MARKEE_TRANS_WIPE; return true; }
    if (strcasecmp(s, "slide-right") == 0) { *out = MARKEE_TRANS_SLIDE_RIGHT; return true; }
    if (strcasecmp(s, "slide-down") == 0) { *out = MARKEE_TRANS_SLIDE_DOWN; return true; }
    if (strcasecmp(s, "wipe-left") == 0) { *out = MARKEE_TRANS_WIPE_LEFT; return true; }
    if (strcasecmp(s, "wipe-up") == 0) { *out = MARKEE_TRANS_WIPE_UP; return true; }
    if (strcasecmp(s, "wipe-down") == 0) { *out = MARKEE_TRANS_WIPE_DOWN; return true; }
    if (strcasecmp(s, "split") == 0) { *out = MARKEE_TRANS_SPLIT; return true; }
    if (strcasecmp(s, "blinds") == 0) { *out = MARKEE_TRANS_BLINDS; return true; }
    if (strcasecmp(s, "dissolve") == 0) { *out = MARKEE_TRANS_DISSOLVE; return true; }
    if (strcasecmp(s, "dip") == 0 || strcasecmp(s, "dip-black") == 0) { *out = MARKEE_TRANS_DIP; return true; }
    if (strcasecmp(s, "center-out") == 0 || strcasecmp(s, "iris") == 0) {
        *out = MARKEE_TRANS_CENTER_OUT;
        return true;
    }
    return false;
}

static void stop_transition_unlocked(MarkeeDisplay *disp) {
    disp->trans.type = MARKEE_TRANS_NONE;
    disp->trans.has_start_time = false;
}

static void stop_active_unlocked(MarkeeDisplay *disp) {
    display_notify_cancel_unlocked(disp);
    display_clear_after_cancel_unlocked(disp);
    stop_scroll_unlocked(disp);
    stop_widget_unlocked(disp);
    display_stop_gif_unlocked(disp);
    stop_transition_unlocked(disp);
}

static void apply_transition_unlocked(const MarkeeDisplay *disp, uint8_t *out_rgb);

void display_capture_transition_from(MarkeeDisplay *disp, uint8_t *out_from) {
    if (!disp || !out_from || !disp->pixels) return;
    pthread_mutex_lock(&disp->lock);
    memcpy(out_from, disp->pixels, disp->frame_bytes);
    apply_transition_unlocked(disp, out_from);
    pthread_mutex_unlock(&disp->lock);
}

void display_activate_transition(MarkeeDisplay *disp, const uint8_t *from_pixels,
                                 MarkeeTransitionType type, int duration_ms) {
    if (!disp || !from_pixels || type == MARKEE_TRANS_NONE || !disp->trans.from_pixels) return;
    if (duration_ms < 50) duration_ms = 50;
    if (duration_ms > 5000) duration_ms = 5000;
    pthread_mutex_lock(&disp->lock);
    memcpy(disp->trans.from_pixels, from_pixels, disp->frame_bytes);
    disp->trans.type = type;
    disp->trans.duration_sec = (double)duration_ms / 1000.0;
    disp->trans.has_start_time = disp->has_tick_time;
    disp->trans.start_time = disp->has_tick_time ? disp->last_tick_time : 0.0;
    pthread_mutex_unlock(&disp->lock);
}

/* Stateless 32-bit integer hash (lowbias32): a fixed pseudo-random order for dissolve. */
static uint32_t transition_hash32(uint32_t v) {
    v ^= v >> 16;
    v *= 0x7feb352dU;
    v ^= v >> 15;
    v *= 0x846ca68bU;
    v ^= v >> 16;
    return v;
}

static void copy_px(uint8_t *out, const uint8_t *src, size_t i) {
    out[i + 0] = src[i + 0];
    out[i + 1] = src[i + 1];
    out[i + 2] = src[i + 2];
}

static void apply_transition_unlocked(const MarkeeDisplay *disp, uint8_t *out_rgb) {
    if (disp->trans.type == MARKEE_TRANS_NONE || !disp->trans.from_pixels) return;
    double t = 0.0;
    if (disp->trans.has_start_time && disp->has_tick_time && disp->trans.duration_sec > 0.0) {
        t = (disp->last_tick_time - disp->trans.start_time) / disp->trans.duration_sec;
    }
    if (t <= 0.0) {
        memcpy(out_rgb, disp->trans.from_pixels, disp->frame_bytes);
        return;
    }
    if (t >= 1.0) return;

    const int w = disp->width;
    const int h = disp->height;
    const uint8_t *from = disp->trans.from_pixels;
    const uint8_t *to = disp->pixels;

    if (disp->trans.type == MARKEE_TRANS_FADE) {
        double inv = 1.0 - t;
        for (size_t i = 0; i < disp->frame_bytes; i++) {
            out_rgb[i] = (uint8_t)lround((double)from[i] * inv + (double)to[i] * t);
        }
    } else if (disp->trans.type == MARKEE_TRANS_WIPE) {
        int split = (int)lround(t * (double)w);
        for (int y = 0; y < h; y++) {
            size_t row = (size_t)y * (size_t)w * 3;
            if (split > 0) memcpy(out_rgb + row, to + row, (size_t)split * 3);
            if (split < w) memcpy(out_rgb + row + (size_t)split * 3,
                                  from + row + (size_t)split * 3, (size_t)(w - split) * 3);
        }
    } else if (disp->trans.type == MARKEE_TRANS_SLIDE_LEFT) {
        double eased = 1.0 - (1.0 - t) * (1.0 - t);
        int shift = (int)lround(eased * (double)w);
        for (int y = 0; y < h; y++) {
            size_t row = (size_t)y * (size_t)w * 3;
            int from_vis = w - shift;
            if (from_vis > 0) {
                memcpy(out_rgb + row, from + row + (size_t)shift * 3, (size_t)from_vis * 3);
            }
            if (shift > 0) {
                memcpy(out_rgb + row + (size_t)from_vis * 3, to + row, (size_t)shift * 3);
            }
        }
    } else if (disp->trans.type == MARKEE_TRANS_SLIDE_UP) {
        double eased = 1.0 - (1.0 - t) * (1.0 - t);
        int shift = (int)lround(eased * (double)h);
        size_t row_bytes = (size_t)w * 3;
        int from_vis = h - shift;
        for (int y = 0; y < h; y++) {
            if (y < from_vis) {
                memcpy(out_rgb + (size_t)y * row_bytes, from + (size_t)(y + shift) * row_bytes, row_bytes);
            } else {
                memcpy(out_rgb + (size_t)y * row_bytes, to + (size_t)(y - from_vis) * row_bytes, row_bytes);
            }
        }
    } else if (disp->trans.type == MARKEE_TRANS_SLIDE_RIGHT) {
        double eased = 1.0 - (1.0 - t) * (1.0 - t);
        int shift = (int)lround(eased * (double)w);
        for (int y = 0; y < h; y++) {
            size_t row = (size_t)y * (size_t)w * 3;
            int from_vis = w - shift;
            if (shift > 0) {
                memcpy(out_rgb + row, to + row + (size_t)from_vis * 3, (size_t)shift * 3);
            }
            if (from_vis > 0) {
                memcpy(out_rgb + row + (size_t)shift * 3, from + row, (size_t)from_vis * 3);
            }
        }
    } else if (disp->trans.type == MARKEE_TRANS_SLIDE_DOWN) {
        double eased = 1.0 - (1.0 - t) * (1.0 - t);
        int shift = (int)lround(eased * (double)h);
        size_t row_bytes = (size_t)w * 3;
        for (int y = 0; y < h; y++) {
            if (y < shift) {
                memcpy(out_rgb + (size_t)y * row_bytes, to + (size_t)(y + h - shift) * row_bytes, row_bytes);
            } else {
                memcpy(out_rgb + (size_t)y * row_bytes, from + (size_t)(y - shift) * row_bytes, row_bytes);
            }
        }
    } else if (disp->trans.type == MARKEE_TRANS_WIPE_UP || disp->trans.type == MARKEE_TRANS_WIPE_DOWN) {
        int split = (int)lround(t * (double)h);
        size_t row_bytes = (size_t)w * 3;
        bool up = disp->trans.type == MARKEE_TRANS_WIPE_UP;
        for (int y = 0; y < h; y++) {
            bool is_new = up ? (y >= h - split) : (y < split);
            memcpy(out_rgb + (size_t)y * row_bytes, (is_new ? to : from) + (size_t)y * row_bytes, row_bytes);
        }
    } else if (disp->trans.type == MARKEE_TRANS_WIPE_LEFT ||
               disp->trans.type == MARKEE_TRANS_SPLIT ||
               disp->trans.type == MARKEE_TRANS_BLINDS) {
        /* Column-based reveals: decide per column, then copy the whole column. */
        const int blind_w = 8;
        int wipe_split = (int)lround(t * (double)w);
        double half = t * (double)w / 2.0;
        int blind_k = (int)lround(t * (double)blind_w);
        for (int x = 0; x < w; x++) {
            bool is_new;
            if (disp->trans.type == MARKEE_TRANS_WIPE_LEFT) {
                is_new = x >= w - wipe_split;
            } else if (disp->trans.type == MARKEE_TRANS_SPLIT) {
                is_new = fabs((double)x + 0.5 - (double)w / 2.0) < half;
            } else {
                is_new = (x % blind_w) < blind_k;
            }
            const uint8_t *src = is_new ? to : from;
            for (int y = 0; y < h; y++) {
                copy_px(out_rgb, src, ((size_t)y * (size_t)w + (size_t)x) * 3);
            }
        }
    } else if (disp->trans.type == MARKEE_TRANS_DISSOLVE) {
        size_t n = (size_t)w * (size_t)h;
        for (size_t p = 0; p < n; p++) {
            double threshold = (double)(transition_hash32((uint32_t)p) >> 8) / 16777216.0;
            copy_px(out_rgb, threshold < t ? to : from, p * 3);
        }
    } else if (disp->trans.type == MARKEE_TRANS_DIP) {
        /* Fade the old frame to black over the first half, then the new frame in. */
        const uint8_t *src = t < 0.5 ? from : to;
        double k = t < 0.5 ? 1.0 - 2.0 * t : 2.0 * t - 1.0;
        for (size_t i = 0; i < disp->frame_bytes; i++) {
            out_rgb[i] = (uint8_t)lround((double)src[i] * k);
        }
    } else if (disp->trans.type == MARKEE_TRANS_CENTER_OUT) {
        /* Iris: the new frame grows as an ellipse matching the display's aspect
         * ratio, from the center until it covers the corners (radius sqrt(2)). */
        const double cx = (double)w / 2.0, cy = (double)h / 2.0;
        const double r = t * 1.41421356237;
        const double r2 = r * r;
        for (int y = 0; y < h; y++) {
            double dy = ((double)y + 0.5 - cy) / cy;
            for (int x = 0; x < w; x++) {
                double dx = ((double)x + 0.5 - cx) / cx;
                size_t i = ((size_t)y * (size_t)w + (size_t)x) * 3;
                copy_px(out_rgb, (dx * dx + dy * dy <= r2) ? to : from, i);
            }
        }
    }
}

void display_notify_cancel_unlocked(MarkeeDisplay *disp) {
    if (!disp) return;
    for (size_t i = 0; i < disp->notify.saved_gif.count && i < MARKEE_MAX_GIF_LAYERS; i++) {
        gif_free(disp->notify.saved_gif.layers[i].gif);
        disp->notify.saved_gif.layers[i].gif = NULL;
    }
    memset(disp->notify.saved_gif.layers, 0, sizeof(disp->notify.saved_gif.layers));
    disp->notify.saved_gif.count = 0;
    disp->notify.saved_gif.active = false;
    disp->notify.active = false;
    disp->notify.has_start_time = false;
    disp->notify.duration_sec = 0.0;
}

void display_clear_after_cancel_unlocked(MarkeeDisplay *disp) {
    if (!disp) return;
    disp->clear_after_active = false;
    disp->clear_after_has_start_time = false;
    disp->clear_after_sec = 0.0;
}

void display_clear_after_begin_unlocked(MarkeeDisplay *disp, double clear_after_sec) {
    if (!disp || clear_after_sec <= 0.0) return;
    disp->clear_after_active = true;
    disp->clear_after_sec = clear_after_sec;
    disp->clear_after_has_start_time = disp->has_tick_time;
    disp->clear_after_start_time = disp->has_tick_time ? disp->last_tick_time : 0.0;
}

void display_notify_begin_unlocked(MarkeeDisplay *disp, double ttl_sec) {
    if (!disp || ttl_sec <= 0.0) return;
    if (!disp->notify.active) {
        if (disp->notify.saved_pixels && disp->pixels) {
            memcpy(disp->notify.saved_pixels, disp->pixels, disp->frame_bytes);
        }
        disp->notify.saved_demo_active = disp->demo_active;
        snprintf(disp->notify.saved_accessible_text, sizeof(disp->notify.saved_accessible_text),
                 "%s", disp->accessible_text);

        disp->notify.saved_scroll = disp->scroll;
        disp->notify.saved_scroll.bg_pixels = disp->notify.saved_scroll_bg;
        if (disp->notify.saved_scroll_bg && disp->scroll.bg_pixels) {
            memcpy(disp->notify.saved_scroll_bg, disp->scroll.bg_pixels, disp->frame_bytes);
        }

        disp->notify.saved_widget = disp->widget;
        disp->notify.saved_widget.bg_pixels = disp->notify.saved_widget_bg;
        if (disp->notify.saved_widget_bg && disp->widget.bg_pixels) {
            memcpy(disp->notify.saved_widget_bg, disp->widget.bg_pixels, disp->frame_bytes);
        }

        /* Move active GIF layer ownership into notify.saved_gif */
        disp->notify.saved_gif = disp->gif;
        disp->notify.saved_gif.bg_pixels = disp->notify.saved_gif_bg;
        if (disp->notify.saved_gif_bg && disp->gif.bg_pixels) {
            memcpy(disp->notify.saved_gif_bg, disp->gif.bg_pixels, disp->frame_bytes);
        }
        memset(disp->gif.layers, 0, sizeof(disp->gif.layers));
        disp->gif.count = 0;
        disp->gif.active = false;
        disp->gif.has_last_time = false;
    }
    disp->notify.active = true;
    disp->notify.duration_sec = ttl_sec;
    disp->notify.has_start_time = disp->has_tick_time;
    disp->notify.start_time = disp->has_tick_time ? disp->last_tick_time : 0.0;
}

static void display_notify_restore_unlocked(MarkeeDisplay *disp) {
    if (!disp || !disp->notify.active) return;

    display_stop_gif_unlocked(disp);
    stop_transition_unlocked(disp);
    if (disp->pixels && disp->notify.saved_pixels) {
        memcpy(disp->pixels, disp->notify.saved_pixels, disp->frame_bytes);
    }
    disp->demo_active = disp->notify.saved_demo_active;
    snprintf(disp->accessible_text, sizeof(disp->accessible_text),
             "%s", disp->notify.saved_accessible_text);

    uint8_t *scroll_bg = disp->scroll.bg_pixels;
    disp->scroll = disp->notify.saved_scroll;
    disp->scroll.bg_pixels = scroll_bg;
    if (scroll_bg && disp->notify.saved_scroll_bg) {
        memcpy(scroll_bg, disp->notify.saved_scroll_bg, disp->frame_bytes);
    }

    uint8_t *widget_bg = disp->widget.bg_pixels;
    disp->widget = disp->notify.saved_widget;
    disp->widget.bg_pixels = widget_bg;
    if (widget_bg && disp->notify.saved_widget_bg) {
        memcpy(widget_bg, disp->notify.saved_widget_bg, disp->frame_bytes);
    }

    uint8_t *gif_bg = disp->gif.bg_pixels;
    disp->gif = disp->notify.saved_gif;
    disp->gif.bg_pixels = gif_bg;
    disp->gif.has_last_time = false;
    if (gif_bg && disp->notify.saved_gif_bg) {
        memcpy(gif_bg, disp->notify.saved_gif_bg, disp->frame_bytes);
    }

    memset(disp->notify.saved_gif.layers, 0, sizeof(disp->notify.saved_gif.layers));
    disp->notify.saved_gif.count = 0;
    disp->notify.saved_gif.active = false;
    disp->notify.active = false;
    disp->notify.has_start_time = false;
    disp->notify.duration_sec = 0.0;
}

bool display_notify_dismiss(MarkeeDisplay *disp) {
    if (!disp) return false;
    pthread_mutex_lock(&disp->lock);
    bool was_active = disp->notify.active;
    if (was_active) {
        display_notify_restore_unlocked(disp);
    }
    pthread_mutex_unlock(&disp->lock);
    return was_active;
}

bool display_get_notify_status(MarkeeDisplay *disp, double *out_ttl, double *out_remaining) {
    if (!disp) return false;
    pthread_mutex_lock(&disp->lock);
    bool active = disp->notify.active;
    if (active) {
        if (out_ttl) *out_ttl = disp->notify.duration_sec;
        double rem = disp->notify.duration_sec;
        if (disp->notify.has_start_time && disp->has_tick_time) {
            double elapsed = disp->last_tick_time - disp->notify.start_time;
            if (elapsed > 0.0) rem -= elapsed;
            if (rem < 0.0) rem = 0.0;
        }
        if (out_remaining) *out_remaining = rem;
    }
    pthread_mutex_unlock(&disp->lock);
    return active;
}

bool display_init(MarkeeDisplay *disp, int width, int height, bool start_demo) {
    if (!disp) return false;
    if (width < MARKEE_MIN_DIM || width > MARKEE_MAX_DIM ||
        height < MARKEE_MIN_DIM || height > MARKEE_MAX_DIM) {
        return false;
    }

    memset(disp, 0, sizeof(*disp));
    size_t frame_bytes = (size_t)width * (size_t)height * MARKEE_CHANNELS;
    uint8_t *pixels = calloc(frame_bytes, 1);
    uint8_t *demo_buf = calloc(frame_bytes, 1);
    uint8_t *bg_pixels = calloc(frame_bytes, 1);
    uint8_t *gif_bg_pixels = calloc(frame_bytes, 1);
    uint8_t *widget_bg_pixels = calloc(frame_bytes, 1);
    uint8_t *notify_px = calloc(frame_bytes, 1);
    uint8_t *notify_scroll_bg = calloc(frame_bytes, 1);
    uint8_t *notify_gif_bg = calloc(frame_bytes, 1);
    uint8_t *notify_widget_bg = calloc(frame_bytes, 1);
    uint8_t *trans_from = calloc(frame_bytes, 1);
    if (!pixels || !demo_buf || !bg_pixels || !gif_bg_pixels || !widget_bg_pixels ||
        !notify_px || !notify_scroll_bg || !notify_gif_bg || !notify_widget_bg || !trans_from) {
        goto fail_bufs;
    }

    if (pthread_mutex_init(&disp->lock, NULL) != 0) {
        goto fail_bufs;
    }
    if (pthread_cond_init(&disp->event_cond, NULL) != 0) {
        pthread_mutex_destroy(&disp->lock);
        goto fail_bufs;
    }
    if (pthread_mutex_init(&disp->png_lock, NULL) != 0) {
        pthread_cond_destroy(&disp->event_cond);
        pthread_mutex_destroy(&disp->lock);
        goto fail_bufs;
    }

    disp->width = width;
    disp->height = height;
    disp->frame_bytes = frame_bytes;
    disp->pixels = pixels;
    disp->demo_buf = demo_buf;
    disp->scroll.bg_pixels = bg_pixels;
    disp->gif.bg_pixels = gif_bg_pixels;
    disp->widget.bg_pixels = widget_bg_pixels;
    disp->trans.from_pixels = trans_from;
    disp->notify.saved_pixels = notify_px;
    disp->notify.saved_scroll_bg = notify_scroll_bg;
    disp->notify.saved_gif_bg = notify_gif_bg;
    disp->notify.saved_widget_bg = notify_widget_bg;
    disp->brightness = 100;
    disp->idle_brightness = 20;
    disp->demo_active = start_demo;
    snprintf(disp->accessible_text, sizeof(disp->accessible_text), "%s",
             start_demo ? "Demo animation" : "Blank");
    disp->next_event_id = 1;
    return true;

fail_bufs:
    free(pixels);
    free(demo_buf);
    free(bg_pixels);
    free(gif_bg_pixels);
    free(widget_bg_pixels);
    free(notify_px);
    free(notify_scroll_bg);
    free(notify_gif_bg);
    free(notify_widget_bg);
    free(trans_from);
    return false;
}

void display_destroy(MarkeeDisplay *disp) {
    if (!disp) return;
    display_signal_shutdown(disp);
    display_notify_cancel_unlocked(disp);
    display_stop_gif_unlocked(disp);
    pthread_mutex_destroy(&disp->png_lock);
    pthread_cond_destroy(&disp->event_cond);
    pthread_mutex_destroy(&disp->lock);
    free(disp->pixels);
    free(disp->demo_buf);
    free(disp->scroll.bg_pixels);
    free(disp->gif.bg_pixels);
    free(disp->widget.bg_pixels);
    free(disp->trans.from_pixels);
    free(disp->notify.saved_pixels);
    free(disp->notify.saved_scroll_bg);
    free(disp->notify.saved_gif_bg);
    free(disp->notify.saved_widget_bg);
    free(disp->rec.frames);
    disp->pixels = NULL;
    disp->demo_buf = NULL;
    disp->scroll.bg_pixels = NULL;
    disp->gif.bg_pixels = NULL;
    disp->widget.bg_pixels = NULL;
    disp->trans.from_pixels = NULL;
    disp->notify.saved_pixels = NULL;
    disp->notify.saved_scroll_bg = NULL;
    disp->notify.saved_gif_bg = NULL;
    disp->notify.saved_widget_bg = NULL;
    disp->rec.frames = NULL;
}

bool display_record_start(MarkeeDisplay *disp, int fps, size_t max_frames) {
    if (!disp || !disp->pixels) return false;
    if (fps < 2) fps = 2;
    if (fps > 30) fps = 30;
    if (max_frames == 0) max_frames = 300;
    size_t max_by_mem = MARKEE_GIF_MAX_BYTES / disp->frame_bytes;
    if (max_by_mem == 0) max_by_mem = 1;
    if (max_frames > max_by_mem) max_frames = max_by_mem;
    if (max_frames > 1200) max_frames = 1200;

    pthread_mutex_lock(&disp->lock);
    free(disp->rec.frames);
    disp->rec.frames = NULL;
    disp->rec.frame_count = 0;
    disp->rec.frame_cap = 0;
    disp->rec.fps = fps;
    disp->rec.max_frames = max_frames;
    disp->rec.active = true;
    disp->rec.has_last_capture = false;
    disp->rec.last_capture_time = 0.0;
    pthread_mutex_unlock(&disp->lock);
    return true;
}

void display_get_record_status(MarkeeDisplay *disp, bool *active, size_t *frames,
                               int *fps, size_t *max_frames) {
    if (!disp) return;
    pthread_mutex_lock(&disp->lock);
    if (active) *active = disp->rec.active;
    if (frames) *frames = disp->rec.frame_count;
    if (fps) *fps = disp->rec.fps;
    if (max_frames) *max_frames = disp->rec.max_frames;
    pthread_mutex_unlock(&disp->lock);
}

bool display_record_stop(MarkeeDisplay *disp, uint8_t **out_gif, size_t *out_len) {
    if (out_gif) *out_gif = NULL;
    if (out_len) *out_len = 0;
    if (!disp || !out_gif || !out_len) return false;

    pthread_mutex_lock(&disp->lock);
    uint8_t *frames = disp->rec.frames;
    size_t count = disp->rec.frame_count;
    int fps = disp->rec.fps > 0 ? disp->rec.fps : 15;
    disp->rec.frames = NULL;
    disp->rec.frame_count = 0;
    disp->rec.frame_cap = 0;
    disp->rec.active = false;
    disp->rec.has_last_capture = false;
    pthread_mutex_unlock(&disp->lock);

    if (!frames || count == 0) {
        free(frames);
        return false;
    }

    uint16_t delay_cs = (uint16_t)lround(100.0 / (double)fps);
    if (delay_cs < 2) delay_cs = 2;
    bool ok = gif_encode_frames(frames, count, disp->width, disp->height, delay_cs,
                                out_gif, out_len);
    free(frames);
    return ok;
}

static void record_maybe_capture(MarkeeDisplay *disp, double time_sec) {
    pthread_mutex_lock(&disp->lock);
    if (!disp->rec.active) {
        pthread_mutex_unlock(&disp->lock);
        return;
    }
    double interval = 1.0 / (double)(disp->rec.fps > 0 ? disp->rec.fps : 15);
    if (disp->rec.has_last_capture && (time_sec - disp->rec.last_capture_time) < interval - 1e-4) {
        pthread_mutex_unlock(&disp->lock);
        return;
    }
    if (disp->rec.frame_count >= disp->rec.max_frames) {
        disp->rec.active = false;
        pthread_mutex_unlock(&disp->lock);
        return;
    }
    if (disp->rec.frame_count == disp->rec.frame_cap) {
        size_t ncap = disp->rec.frame_cap ? disp->rec.frame_cap * 2 : 32;
        if (ncap > disp->rec.max_frames) ncap = disp->rec.max_frames;
        uint8_t *nb = realloc(disp->rec.frames, ncap * disp->frame_bytes);
        if (!nb) {
            disp->rec.active = false;
            pthread_mutex_unlock(&disp->lock);
            return;
        }
        disp->rec.frames = nb;
        disp->rec.frame_cap = ncap;
    }
    uint8_t *dst = disp->rec.frames + disp->rec.frame_count * disp->frame_bytes;
    memcpy(dst, disp->pixels, disp->frame_bytes);
    apply_transition_unlocked(disp, dst);
    if (disp->mono_enabled) {
        apply_monochrome_buffer(dst, disp->frame_bytes,
                                disp->mono_r, disp->mono_g, disp->mono_b);
    }
    disp->rec.frame_count++;
    disp->rec.last_capture_time = time_sec;
    disp->rec.has_last_capture = true;
    pthread_mutex_unlock(&disp->lock);
}

const char *display_event_type_name(MarkeeEventType type) {
    switch (type) {
        case MARKEE_EVT_CLICK:  return "click";
        case MARKEE_EVT_BUTTON: return "button";
        case MARKEE_EVT_FRAME:  return "frame";
        default:                return "unknown";
    }
}

void display_push_event_unlocked(MarkeeDisplay *disp, MarkeeEventType type,
                                 int x, int y, const char *detail) {
    if (!disp) return;
    size_t slot;
    if (disp->event_count < MARKEE_EVENT_RING_CAP) {
        slot = (disp->event_head + disp->event_count) % MARKEE_EVENT_RING_CAP;
        disp->event_count++;
    } else {
        slot = disp->event_head;
        disp->event_head = (disp->event_head + 1) % MARKEE_EVENT_RING_CAP;
    }
    MarkeeEvent *ev = &disp->events[slot];
    ev->id = disp->next_event_id++;
    ev->type = type;
    ev->x = x;
    ev->y = y;
    snprintf(ev->detail, sizeof(ev->detail), "%s", detail ? detail : "");
    if (disp->has_tick_time) {
        disp->last_activity_time = disp->last_tick_time;
    }
    pthread_cond_broadcast(&disp->event_cond);
}

void display_push_event(MarkeeDisplay *disp, MarkeeEventType type,
                        int x, int y, const char *detail) {
    if (!disp) return;
    pthread_mutex_lock(&disp->lock);
    display_push_event_unlocked(disp, type, x, y, detail);
    pthread_mutex_unlock(&disp->lock);
}

uint64_t display_get_last_event_id(MarkeeDisplay *disp) {
    if (!disp) return 0;
    pthread_mutex_lock(&disp->lock);
    uint64_t id = disp->next_event_id > 0 ? disp->next_event_id - 1 : 0;
    pthread_mutex_unlock(&disp->lock);
    return id;
}

static size_t collect_events_unlocked(const MarkeeDisplay *disp, uint64_t since_id,
                                      MarkeeEvent *out, size_t max_out) {
    size_t n = 0;
    for (size_t i = 0; i < disp->event_count && n < max_out; i++) {
        size_t idx = (disp->event_head + i) % MARKEE_EVENT_RING_CAP;
        if (disp->events[idx].id > since_id) {
            out[n++] = disp->events[idx];
        }
    }
    return n;
}

size_t display_get_events_since(MarkeeDisplay *disp, uint64_t since_id,
                                MarkeeEvent *out, size_t max_out) {
    if (!disp || !out || max_out == 0) return 0;
    pthread_mutex_lock(&disp->lock);
    size_t n = collect_events_unlocked(disp, since_id, out, max_out);
    pthread_mutex_unlock(&disp->lock);
    return n;
}

size_t display_wait_for_events(MarkeeDisplay *disp, uint64_t since_id, int timeout_ms,
                               MarkeeEvent *out, size_t max_out) {
    if (!disp || !out || max_out == 0) return 0;
    pthread_mutex_lock(&disp->lock);
    size_t n = collect_events_unlocked(disp, since_id, out, max_out);
    if (n == 0 && timeout_ms > 0 && !disp->shutting_down) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += timeout_ms / 1000;
        ts.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec += 1;
            ts.tv_nsec -= 1000000000L;
        }
        while (!disp->shutting_down) {
            n = collect_events_unlocked(disp, since_id, out, max_out);
            if (n > 0) break;
            int rc = pthread_cond_timedwait(&disp->event_cond, &disp->lock, &ts);
            if (rc == ETIMEDOUT) {
                n = collect_events_unlocked(disp, since_id, out, max_out);
                break;
            }
        }
    }
    pthread_mutex_unlock(&disp->lock);
    return n;
}

void display_signal_shutdown(MarkeeDisplay *disp) {
    if (!disp) return;
    pthread_mutex_lock(&disp->lock);
    disp->shutting_down = true;
    pthread_cond_broadcast(&disp->event_cond);
    pthread_mutex_unlock(&disp->lock);
}

void display_clear(MarkeeDisplay *disp, bool stop_demo) {
    if (!disp || !disp->pixels) return;
    pthread_mutex_lock(&disp->lock);
    stop_active_unlocked(disp);
    memset(disp->pixels, 0, disp->frame_bytes);
    if (stop_demo) {
        disp->demo_active = false;
        display_set_accessible_text_unlocked(disp, "Blank");
        disp->frames_received++;
        display_push_event_unlocked(disp, MARKEE_EVT_FRAME, -1, -1, "clear");
    }
    pthread_mutex_unlock(&disp->lock);
}

void display_fill(MarkeeDisplay *disp, uint8_t r, uint8_t g, uint8_t b, bool stop_demo) {
    if (!disp || !disp->pixels) return;
    pthread_mutex_lock(&disp->lock);
    stop_active_unlocked(disp);
    for (size_t i = 0; i < disp->frame_bytes; i += 3) {
        disp->pixels[i + 0] = r;
        disp->pixels[i + 1] = g;
        disp->pixels[i + 2] = b;
    }
    if (stop_demo) {
        disp->demo_active = false;
        disp->frames_received++;
        display_push_event_unlocked(disp, MARKEE_EVT_FRAME, -1, -1, "fill");
    }
    pthread_mutex_unlock(&disp->lock);
}

MarkeeResult display_set_pixel(MarkeeDisplay *disp, int x, int y,
                               uint8_t r, uint8_t g, uint8_t b, bool stop_demo) {
    if (!disp || !disp->pixels) return MARKEE_ERR_INVALID_ARG;
    if (x < 0 || x >= disp->width || y < 0 || y >= disp->height) {
        return MARKEE_ERR_OUT_OF_RANGE;
    }
    size_t idx = ((size_t)y * (size_t)disp->width + (size_t)x) * 3;
    pthread_mutex_lock(&disp->lock);
    stop_active_unlocked(disp);
    disp->pixels[idx + 0] = r;
    disp->pixels[idx + 1] = g;
    disp->pixels[idx + 2] = b;
    if (stop_demo) {
        disp->demo_active = false;
        disp->frames_received++;
        display_push_event_unlocked(disp, MARKEE_EVT_FRAME, x, y, "pixel");
    }
    pthread_mutex_unlock(&disp->lock);
    return MARKEE_OK;
}

MarkeeResult display_get_pixel(MarkeeDisplay *disp, int x, int y,
                               uint8_t *r, uint8_t *g, uint8_t *b) {
    if (!disp || !disp->pixels || !r || !g || !b) return MARKEE_ERR_INVALID_ARG;
    if (x < 0 || x >= disp->width || y < 0 || y >= disp->height) {
        return MARKEE_ERR_OUT_OF_RANGE;
    }
    size_t idx = ((size_t)y * (size_t)disp->width + (size_t)x) * 3;
    pthread_mutex_lock(&disp->lock);
    uint8_t pr = disp->pixels[idx + 0];
    uint8_t pg = disp->pixels[idx + 1];
    uint8_t pb = disp->pixels[idx + 2];
    bool mono = disp->mono_enabled;
    uint8_t tr = disp->mono_r, tg = disp->mono_g, tb = disp->mono_b;
    pthread_mutex_unlock(&disp->lock);

    if (mono) {
        pthread_once(&g_lut_once, init_srgb_lut);
        apply_monochrome_pixel(pr, pg, pb,
                               g_srgb_lut[tr], g_srgb_lut[tg], g_srgb_lut[tb],
                               r, g, b);
    } else {
        *r = pr;
        *g = pg;
        *b = pb;
    }
    return MARKEE_OK;
}

MarkeeResult display_set_raw_rgb(MarkeeDisplay *disp, const uint8_t *rgb, size_t len,
                                 bool stop_demo) {
    if (!disp || !disp->pixels || !rgb) return MARKEE_ERR_INVALID_ARG;
    if (len != disp->frame_bytes) return MARKEE_ERR_WRONG_DIMENSIONS;

    pthread_mutex_lock(&disp->lock);
    stop_active_unlocked(disp);
    memcpy(disp->pixels, rgb, disp->frame_bytes);
    if (stop_demo) {
        disp->demo_active = false;
        display_set_accessible_text_unlocked(disp, "Image");
        disp->frames_received++;
        display_push_event_unlocked(disp, MARKEE_EVT_FRAME, -1, -1, "frame");
    }
    pthread_mutex_unlock(&disp->lock);
    return MARKEE_OK;
}

bool display_get_raw_rgb(MarkeeDisplay *disp, uint8_t *out_rgb, size_t out_cap) {
    if (!disp || !disp->pixels || !out_rgb || out_cap < disp->frame_bytes) return false;
    pthread_mutex_lock(&disp->lock);
    memcpy(out_rgb, disp->pixels, disp->frame_bytes);
    apply_transition_unlocked(disp, out_rgb);
    bool mono = disp->mono_enabled;
    uint8_t tr = disp->mono_r, tg = disp->mono_g, tb = disp->mono_b;
    pthread_mutex_unlock(&disp->lock);

    if (mono) {
        apply_monochrome_buffer(out_rgb, disp->frame_bytes, tr, tg, tb);
    }
    return true;
}

static uint8_t compute_effective_brightness_unlocked(const MarkeeDisplay *disp) {
    uint8_t b = disp->brightness;
    if (disp->idle_dim_sec <= 0.0 || !disp->has_tick_time) return b;
    double idle = disp->last_tick_time - disp->last_activity_time;
    if (idle < disp->idle_dim_sec) return b;
    uint8_t target = disp->idle_brightness < b ? disp->idle_brightness : b;
    double fade = (idle - disp->idle_dim_sec); /* 1-second smooth ramp */
    if (fade >= 1.0) return target;
    double cur = (double)b + ((double)target - (double)b) * fade;
    if (cur < 0.0) cur = 0.0;
    if (cur > 100.0) cur = 100.0;
    return (uint8_t)lround(cur);
}

bool display_snapshot(MarkeeDisplay *disp, uint8_t *out_rgb, size_t out_cap,
                      uint8_t *out_brightness) {
    if (!disp || !disp->pixels || !out_rgb || out_cap < disp->frame_bytes) return false;
    pthread_mutex_lock(&disp->lock);
    memcpy(out_rgb, disp->pixels, disp->frame_bytes);
    apply_transition_unlocked(disp, out_rgb);
    if (out_brightness) {
        *out_brightness = compute_effective_brightness_unlocked(disp);
    }
    bool mono = disp->mono_enabled;
    uint8_t tr = disp->mono_r, tg = disp->mono_g, tb = disp->mono_b;
    pthread_mutex_unlock(&disp->lock);

    if (mono) {
        apply_monochrome_buffer(out_rgb, disp->frame_bytes, tr, tg, tb);
    }
    return true;
}

void display_set_brightness(MarkeeDisplay *disp, uint8_t brightness) {
    if (!disp) return;
    if (brightness > 100) brightness = 100;
    pthread_mutex_lock(&disp->lock);
    disp->brightness = brightness;
    if (disp->has_tick_time) {
        disp->last_activity_time = disp->last_tick_time;
    }
    pthread_mutex_unlock(&disp->lock);
}

void display_set_idle_dim(MarkeeDisplay *disp, double timeout_sec, uint8_t idle_brightness) {
    if (!disp) return;
    if (!(timeout_sec >= 0.0)) timeout_sec = 0.0;
    if (idle_brightness > 100) idle_brightness = 100;
    pthread_mutex_lock(&disp->lock);
    disp->idle_dim_sec = timeout_sec;
    disp->idle_brightness = idle_brightness;
    if (disp->has_tick_time) {
        disp->last_activity_time = disp->last_tick_time;
    }
    pthread_mutex_unlock(&disp->lock);
}

void display_get_idle_dim(MarkeeDisplay *disp, double *timeout_sec,
                          uint8_t *idle_brightness, bool *is_dimmed) {
    if (!disp) return;
    pthread_mutex_lock(&disp->lock);
    if (timeout_sec) *timeout_sec = disp->idle_dim_sec;
    if (idle_brightness) *idle_brightness = disp->idle_brightness;
    if (is_dimmed) {
        *is_dimmed = (disp->idle_dim_sec > 0.0 && disp->has_tick_time &&
                      (disp->last_tick_time - disp->last_activity_time) >= disp->idle_dim_sec);
    }
    pthread_mutex_unlock(&disp->lock);
}

void display_touch_activity(MarkeeDisplay *disp) {
    if (!disp) return;
    pthread_mutex_lock(&disp->lock);
    if (disp->has_tick_time) {
        disp->last_activity_time = disp->last_tick_time;
    }
    pthread_mutex_unlock(&disp->lock);
}

void display_set_accessible_text_unlocked(MarkeeDisplay *disp, const char *text) {
    if (!disp) return;
    snprintf(disp->accessible_text, sizeof(disp->accessible_text), "%s",
             (text && *text) ? text : "Blank");
}

bool display_get_accessible_text(MarkeeDisplay *disp, char *out, size_t out_size) {
    if (!disp || !out || out_size == 0) return false;
    pthread_mutex_lock(&disp->lock);
    snprintf(out, out_size, "%s", disp->accessible_text[0] ? disp->accessible_text : "Blank");
    pthread_mutex_unlock(&disp->lock);
    return true;
}

uint8_t display_get_brightness(MarkeeDisplay *disp) {
    if (!disp) return 100;
    pthread_mutex_lock(&disp->lock);
    uint8_t b = disp->brightness;
    pthread_mutex_unlock(&disp->lock);
    return b;
}

void display_set_window_info(MarkeeDisplay *disp, const MarkeeWindowInfo *info) {
    if (!disp || !info) return;
    pthread_mutex_lock(&disp->lock);
    disp->window = *info;
    pthread_mutex_unlock(&disp->lock);
}

void display_get_window_info(MarkeeDisplay *disp, MarkeeWindowInfo *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!disp) return;
    pthread_mutex_lock(&disp->lock);
    *out = disp->window;
    pthread_mutex_unlock(&disp->lock);
}

void display_set_monochrome(MarkeeDisplay *disp, bool enabled,
                            uint8_t r, uint8_t g, uint8_t b) {
    if (!disp) return;
    pthread_mutex_lock(&disp->lock);
    disp->mono_enabled = enabled;
    if (enabled) {
        disp->mono_r = r;
        disp->mono_g = g;
        disp->mono_b = b;
    }
    pthread_mutex_unlock(&disp->lock);
}

void display_get_monochrome(MarkeeDisplay *disp, bool *enabled,
                            uint8_t *r, uint8_t *g, uint8_t *b) {
    if (!disp) return;
    pthread_mutex_lock(&disp->lock);
    if (enabled) *enabled = disp->mono_enabled;
    if (r) *r = disp->mono_r;
    if (g) *g = disp->mono_g;
    if (b) *b = disp->mono_b;
    pthread_mutex_unlock(&disp->lock);
}

void display_set_demo(MarkeeDisplay *disp, bool active) {
    if (!disp) return;
    if (active) {
        display_set_program(disp, 0, NULL, "Demo animation");
        return;
    }
    pthread_mutex_lock(&disp->lock);
    disp->demo_active = false;
    pthread_mutex_unlock(&disp->lock);
}

void display_set_program(MarkeeDisplay *disp, int program, MarkeeProgramRender render,
                         const char *accessible_text) {
    if (!disp) return;
    pthread_mutex_lock(&disp->lock);
    stop_active_unlocked(disp);
    display_set_accessible_text_unlocked(disp, accessible_text);
    disp->program = program;
    disp->program_render = render;
    disp->demo_active = true;
    pthread_mutex_unlock(&disp->lock);
}

int display_get_program(MarkeeDisplay *disp) {
    if (!disp) return -1;
    pthread_mutex_lock(&disp->lock);
    int program = disp->demo_active ? disp->program : -1;
    pthread_mutex_unlock(&disp->lock);
    return program;
}

bool display_is_program_owned(MarkeeDisplay *disp, int program) {
    if (!disp || program < 0) return false;
    pthread_mutex_lock(&disp->lock);
    bool owned = (disp->demo_active || (disp->notify.active && disp->notify.saved_demo_active)) &&
                 disp->program == program;
    pthread_mutex_unlock(&disp->lock);
    return owned;
}

bool display_is_demo_active(MarkeeDisplay *disp) {
    if (!disp) return false;
    pthread_mutex_lock(&disp->lock);
    bool active = disp->demo_active && disp->program == 0;
    pthread_mutex_unlock(&disp->lock);
    return active;
}

uint64_t display_get_frames_received(MarkeeDisplay *disp) {
    if (!disp) return 0;
    pthread_mutex_lock(&disp->lock);
    uint64_t count = disp->frames_received;
    pthread_mutex_unlock(&disp->lock);
    return count;
}

bool display_has_png_magic(const uint8_t *data, size_t len) {
    return data && len >= sizeof(PNG_SIG) && memcmp(data, PNG_SIG, sizeof(PNG_SIG)) == 0;
}

MarkeeResult display_load_png(MarkeeDisplay *disp, const uint8_t *png_data, size_t png_len,
                              int *actual_w, int *actual_h) {
    if (actual_w) *actual_w = 0;
    if (actual_h) *actual_h = 0;
    if (!disp || !disp->pixels || !display_has_png_magic(png_data, png_len) ||
        png_len > MARKEE_MAX_BODY_BYTES) {
        return MARKEE_ERR_INVALID_PNG;
    }

    uint8_t *decoded = malloc(disp->frame_bytes);
    if (!decoded) {
        return MARKEE_ERR_ENCODE_FAILED;
    }

    pthread_mutex_lock(&disp->png_lock);
    uint8_t *rgba = NULL;
    int img_w = 0, img_h = 0;
    bool ok = png_decode_rgba(png_data, png_len, &rgba, &img_w, &img_h);
    pthread_mutex_unlock(&disp->png_lock);
    if (!ok || !rgba) {
        free(decoded);
        return MARKEE_ERR_INVALID_PNG;
    }

    if (actual_w) *actual_w = img_w;
    if (actual_h) *actual_h = img_h;

    if (img_w != disp->width || img_h != disp->height) {
        free(rgba);
        free(decoded);
        return MARKEE_ERR_WRONG_DIMENSIONS;
    }

    size_t pixel_count = (size_t)disp->width * (size_t)disp->height;
    for (size_t i = 0; i < pixel_count; i++) {
        uint32_t r = rgba[i * 4 + 0];
        uint32_t g = rgba[i * 4 + 1];
        uint32_t b = rgba[i * 4 + 2];
        uint32_t a = rgba[i * 4 + 3];
        decoded[i * 3 + 0] = (uint8_t)((r * a + 127U) / 255U);
        decoded[i * 3 + 1] = (uint8_t)((g * a + 127U) / 255U);
        decoded[i * 3 + 2] = (uint8_t)((b * a + 127U) / 255U);
    }

    free(rgba);

    MarkeeResult res = display_set_raw_rgb(disp, decoded, disp->frame_bytes, true);
    free(decoded);
    return res;
}

bool display_decode_png_rgba(MarkeeDisplay *disp, const uint8_t *png_data, size_t png_len,
                             uint8_t **out_rgba, int *out_w, int *out_h) {
    if (out_rgba) *out_rgba = NULL;
    if (out_w) *out_w = 0;
    if (out_h) *out_h = 0;
    if (!disp || !out_rgba || !out_w || !out_h ||
        !display_has_png_magic(png_data, png_len) || png_len > MARKEE_MAX_BODY_BYTES) {
        return false;
    }

    pthread_mutex_lock(&disp->png_lock);
    uint8_t *rgba = NULL;
    int img_w = 0, img_h = 0;
    bool ok = png_decode_rgba(png_data, png_len, &rgba, &img_w, &img_h);
    pthread_mutex_unlock(&disp->png_lock);
    if (!ok || !rgba || img_w <= 0 || img_h <= 0 ||
        img_w > MARKEE_GIF_MAX_SRC_DIM || img_h > MARKEE_GIF_MAX_SRC_DIM) {
        free(rgba);
        return false;
    }

    *out_w = img_w;
    *out_h = img_h;
    *out_rgba = rgba;
    return true;
}

MarkeeResult display_encode_png(MarkeeDisplay *disp, uint8_t **out_png, size_t *out_len) {
    if (!disp || !disp->pixels || !out_png || !out_len) return MARKEE_ERR_INVALID_ARG;
    *out_png = NULL;
    *out_len = 0;

    uint8_t *snap = malloc(disp->frame_bytes);
    if (!snap) return MARKEE_ERR_ENCODE_FAILED;
    display_get_raw_rgb(disp, snap, disp->frame_bytes);

    uint8_t *png = NULL;
    size_t file_size = 0;
    pthread_mutex_lock(&disp->png_lock);
    bool ok = png_encode(snap, disp->width, disp->height, 3, &png, &file_size);
    pthread_mutex_unlock(&disp->png_lock);
    free(snap);

    if (!ok || !png || file_size == 0) {
        free(png);
        return MARKEE_ERR_ENCODE_FAILED;
    }

    *out_png = png;
    *out_len = file_size;
    return MARKEE_OK;
}

void display_free_buffer(uint8_t *buf) {
    free(buf);
}

MarkeeResult display_load_gif_ex(MarkeeDisplay *disp, const uint8_t *gif_data, size_t gif_len,
                                 int loop_override, MarkeeGifFitMode fit, double speed,
                                 uint8_t fill_r, uint8_t fill_g, uint8_t fill_b,
                                 MarkeeGifStatus *out_status,
                                 char *err_buf, size_t err_size) {
    if (out_status) memset(out_status, 0, sizeof(*out_status));
    if (err_buf && err_size > 0) err_buf[0] = '\0';

    if (!disp || !disp->pixels || !gif_data || gif_len == 0 ||
        gif_len > MARKEE_MAX_BODY_BYTES) {
        if (err_buf && err_size > 0) snprintf(err_buf, err_size, "invalid GIF data");
        return MARKEE_ERR_INVALID_GIF;
    }

    if (!(speed >= 0.1)) speed = 0.1;
    if (speed > 10.0) speed = 10.0;

    MarkeeGif *gif = NULL;
    if (!gif_decode_fit(gif_data, gif_len, disp->width, disp->height, fit,
                        fill_r, fill_g, fill_b, &gif, err_buf, err_size)) {
        return MARKEE_ERR_INVALID_GIF;
    }

    if (loop_override >= 0) {
        gif->loop_count = (gif->frame_count <= 1) ? 1 : loop_override;
    }

    MarkeeGifStatus status;
    memset(&status, 0, sizeof(status));
    status.active = (gif->frame_count > 1);
    status.paused = false;
    status.speed = speed;
    status.src_width = gif->src_width;
    status.src_height = gif->src_height;
    status.frame_count = gif->frame_count;
    status.current_frame = 0;
    status.total_duration_ms = gif->total_duration_ms;
    status.loop_count = gif->loop_count;
    status.fill_r = gif->bg_r;
    status.fill_g = gif->bg_g;
    status.fill_b = gif->bg_b;

    pthread_mutex_lock(&disp->lock);
    stop_active_unlocked(disp);

    gif_blit_frame(gif, 0, disp->pixels, disp->width, disp->height);
    if (gif->frame_count > 1) {
        if (disp->gif.bg_pixels) {
            for (size_t i = 0; i < disp->frame_bytes; i += 3) {
                disp->gif.bg_pixels[i + 0] = fill_r;
                disp->gif.bg_pixels[i + 1] = fill_g;
                disp->gif.bg_pixels[i + 2] = fill_b;
            }
        }
        disp->gif.layers[0].gif = gif;
        disp->gif.layers[0].current_frame = 0;
        disp->gif.layers[0].loops_done = 0;
        disp->gif.layers[0].finished = false;
        disp->gif.layers[0].accum_ms = 0.0;
        disp->gif.count = 1;
        disp->gif.active = true;
        disp->gif.paused = false;
        disp->gif.speed = speed;
        disp->gif.has_last_time = false;
        disp->gif.last_time = 0.0;
    } else {
        gif_free(gif);
    }

    disp->demo_active = false;
    display_set_accessible_text_unlocked(disp, "Animated GIF");
    disp->frames_received++;
    display_push_event_unlocked(disp, MARKEE_EVT_FRAME, -1, -1, "animate");
    pthread_mutex_unlock(&disp->lock);

    if (out_status) *out_status = status;
    return MARKEE_OK;
}

void display_set_gif_paused(MarkeeDisplay *disp, bool paused) {
    if (!disp) return;
    pthread_mutex_lock(&disp->lock);
    disp->gif.paused = paused;
    disp->gif.has_last_time = false;
    pthread_mutex_unlock(&disp->lock);
}

void display_set_gif_speed(MarkeeDisplay *disp, double speed) {
    if (!disp) return;
    if (!(speed >= 0.1)) speed = 0.1;
    if (speed > 10.0) speed = 10.0;
    pthread_mutex_lock(&disp->lock);
    disp->gif.speed = speed;
    pthread_mutex_unlock(&disp->lock);
}

bool display_get_gif_status(MarkeeDisplay *disp, MarkeeGifStatus *out_status) {
    if (!disp || !out_status) return false;
    memset(out_status, 0, sizeof(*out_status));
    pthread_mutex_lock(&disp->lock);
    bool active = disp->gif.active && disp->gif.count > 0 && disp->gif.layers[0].gif != NULL;
    if (active) {
        size_t idx = 0;
        for (size_t i = 0; i < disp->gif.count; i++) {
            if (!disp->gif.layers[i].finished && disp->gif.layers[i].gif) {
                idx = i;
                break;
            }
        }
        const MarkeeGifLayer *L = &disp->gif.layers[idx];
        out_status->active = true;
        out_status->paused = disp->gif.paused;
        out_status->speed = disp->gif.speed > 0.0 ? disp->gif.speed : 1.0;
        out_status->src_width = L->gif->src_width;
        out_status->src_height = L->gif->src_height;
        out_status->frame_count = L->gif->frame_count;
        out_status->current_frame = L->current_frame;
        out_status->total_duration_ms = L->gif->total_duration_ms;
        out_status->loop_count = L->gif->loop_count;
        out_status->fill_r = L->gif->bg_r;
        out_status->fill_g = L->gif->bg_g;
        out_status->fill_b = L->gif->bg_b;
    }
    pthread_mutex_unlock(&disp->lock);
    return active;
}

bool display_is_gif_active(MarkeeDisplay *disp) {
    if (!disp) return false;
    pthread_mutex_lock(&disp->lock);
    bool active = disp->gif.active && disp->gif.count > 0;
    pthread_mutex_unlock(&disp->lock);
    return active;
}

/* --- Built-in 60 Hz startup demo + scrolling text tick --- */

static void hsv_to_rgb(float h, float s, float v, uint8_t *r, uint8_t *g, uint8_t *b) {
    h = fmodf(h, 360.0f);
    if (h < 0.0f) h += 360.0f;
    float c = v * s;
    float x = c * (1.0f - fabsf(fmodf(h / 60.0f, 2.0f) - 1.0f));
    float m = v - c;
    float rf = 0.0f, gf = 0.0f, bf = 0.0f;

    if (h < 60.0f)       { rf = c; gf = x; bf = 0; }
    else if (h < 120.0f) { rf = x; gf = c; bf = 0; }
    else if (h < 180.0f) { rf = 0; gf = c; bf = x; }
    else if (h < 240.0f) { rf = 0; gf = x; bf = c; }
    else if (h < 300.0f) { rf = x; gf = 0; bf = c; }
    else                 { rf = c; gf = 0; bf = x; }

    *r = (uint8_t)((rf + m) * 255.0f + 0.5f);
    *g = (uint8_t)((gf + m) * 255.0f + 0.5f);
    *b = (uint8_t)((bf + m) * 255.0f + 0.5f);
}

static void put_px(uint8_t *buf, int w, int h, int x, int y,
                   uint8_t r, uint8_t g, uint8_t b) {
    if (x < 0 || x >= w || y < 0 || y >= h) return;
    size_t idx = ((size_t)y * (size_t)w + (size_t)x) * 3;
    buf[idx + 0] = r;
    buf[idx + 1] = g;
    buf[idx + 2] = b;
}

int display_take_pending_alert(MarkeeDisplay *disp) {
    if (!disp) return 0;
    pthread_mutex_lock(&disp->lock);
    int id = disp->pending_alert_sound;
    disp->pending_alert_sound = 0;
    pthread_mutex_unlock(&disp->lock);
    return id;
}

static void render_widget_unlocked(MarkeeDisplay *disp, double time_sec) {
    MarkeeWidgetState *W = &disp->widget;
    if (W->type == MARKEE_WIDGET_NONE) return;

    char text[32] = {0};
    MarkeeColor col = {W->r, W->g, W->b};
    double frac = 0.0;
    bool draw_bar = false;

    if (W->type == MARKEE_WIDGET_CLOCK) {
        time_t now = time(NULL);
        struct tm lt;
        localtime_r(&now, &lt);
        if (strcmp(W->format, "24hm") == 0) {
            strftime(text, sizeof(text), "%H:%M", &lt);
        } else if (strcmp(W->format, "12h") == 0) {
            strftime(text, sizeof(text), "%I:%M:%S", &lt);
        } else if (strcmp(W->format, "12hm") == 0) {
            strftime(text, sizeof(text), "%I:%M", &lt);
        } else {
            strftime(text, sizeof(text), "%H:%M:%S", &lt);
        }
    } else if (W->type == MARKEE_WIDGET_COUNTDOWN) {
        if (!W->has_start_time) {
            W->start_time = time_sec;
            W->has_start_time = true;
        }
        double elapsed = time_sec - W->start_time;
        if (elapsed < 0.0) elapsed = 0.0;
        double rem = W->duration_sec - elapsed;
        if (rem <= 0.0) {
            rem = 0.0;
            col = (MarkeeColor){W->done_r, W->done_g, W->done_b};
            snprintf(text, sizeof(text), "%s", W->done_text[0] ? W->done_text : "00:00");
            if (!W->done_fired) {
                W->done_fired = true;
                if (W->done_sound_id > 0) {
                    disp->pending_alert_sound = W->done_sound_id;
                }
                display_push_event_unlocked(disp, MARKEE_EVT_BUTTON, -1, -1, "countdown_done");
            }
            frac = 0.0;
        } else {
            int total_sec = (int)ceil(rem);
            int hrs = total_sec / 3600;
            int mins = (total_sec % 3600) / 60;
            int secs = total_sec % 60;
            if (hrs > 0) {
                snprintf(text, sizeof(text), "%d:%02d:%02d", hrs, mins, secs);
            } else {
                snprintf(text, sizeof(text), "%02d:%02d", mins, secs);
            }
            frac = (W->duration_sec > 0.0) ? (rem / W->duration_sec) : 0.0;
            if (frac < 0.0) frac = 0.0;
            if (frac > 1.0) frac = 1.0;
        }
        draw_bar = W->show_bar;
    }

    int tw = draw_measure_text(text, W->font);
    int tx = W->x;
    if (W->align == 1) {
        tx = W->has_x ? (W->x - tw / 2) : ((disp->width - tw) / 2);
    } else if (W->align == 2) {
        tx = W->has_x ? (W->x - tw) : (disp->width - tw);
    }
    draw_render_text_buf(disp->pixels, disp->width, disp->height, tx, W->y, text, W->font, col);
    {
        char a11y[64];
        snprintf(a11y, sizeof(a11y), "%s: %s",
                 W->type == MARKEE_WIDGET_CLOCK ? "Clock" : "Timer", text);
        display_set_accessible_text_unlocked(disp, a11y);
    }

    if (draw_bar && disp->height >= 2) {
        int bar_w = (int)lround(frac * (double)disp->width);
        int y0 = disp->height - 2;
        for (int y = y0; y < disp->height; y++) {
            for (int x = 0; x < disp->width; x++) {
                size_t idx = ((size_t)y * (size_t)disp->width + (size_t)x) * 3;
                if (x < bar_w) {
                    disp->pixels[idx + 0] = W->bar_r;
                    disp->pixels[idx + 1] = W->bar_g;
                    disp->pixels[idx + 2] = W->bar_b;
                } else {
                    disp->pixels[idx + 0] = 24;
                    disp->pixels[idx + 1] = 24;
                    disp->pixels[idx + 2] = 30;
                }
            }
        }
    }
}

static void tick_animations(MarkeeDisplay *disp, double time_sec) {
    pthread_mutex_lock(&disp->lock);
    bool gif_active = disp->gif.active && disp->gif.count > 0;
    bool scroll_active = disp->scroll.active && disp->scroll.bg_pixels != NULL;
    bool widget_active = disp->widget.type != MARKEE_WIDGET_NONE && disp->widget.bg_pixels != NULL;
    if (!gif_active && !scroll_active && !widget_active) {
        pthread_mutex_unlock(&disp->lock);
        return;
    }

    bool gif_changed = false;
    bool all_gifs_done = false;

    if (gif_active && !disp->gif.paused) {
        if (!disp->gif.has_last_time) {
            disp->gif.last_time = time_sec;
            disp->gif.has_last_time = true;
        } else {
            double spd = disp->gif.speed > 0.0 ? disp->gif.speed : 1.0;
            double dt_ms = (time_sec - disp->gif.last_time) * 1000.0 * spd;
            disp->gif.last_time = time_sec;
            if (dt_ms > 0.0) {
                size_t still_running = 0;
                for (size_t i = 0; i < disp->gif.count; i++) {
                    MarkeeGifLayer *L = &disp->gif.layers[i];
                    if (L->finished || !L->gif || L->gif->frame_count <= 1) {
                        continue;
                    }
                    MarkeeGif *g = L->gif;
                    L->accum_ms += dt_ms;
                    if (g->loop_count == 0 && g->total_duration_ms > 0 &&
                        L->accum_ms >= (double)g->total_duration_ms) {
                        L->accum_ms = fmod(L->accum_ms, (double)g->total_duration_ms);
                    }
                    while (!L->finished) {
                        double delay = (double)g->delays_ms[L->current_frame];
                        if (delay < 1.0) delay = 100.0;
                        if (L->accum_ms < delay) break;

                        L->accum_ms -= delay;
                        if (L->current_frame + 1 < g->frame_count) {
                            L->current_frame++;
                            gif_changed = true;
                        } else {
                            L->loops_done++;
                            if (g->loop_count > 0 && L->loops_done >= g->loop_count) {
                                L->finished = true;
                                break;
                            }
                            L->current_frame = 0;
                            gif_changed = true;
                        }
                    }
                    if (!L->finished) still_running++;
                }
                if (still_running == 0) {
                    all_gifs_done = true;
                }
            }
        }
    }

    if (gif_changed || all_gifs_done || scroll_active || widget_active) {
        if (gif_active && disp->gif.bg_pixels) {
            memcpy(disp->pixels, disp->gif.bg_pixels, disp->frame_bytes);
            for (size_t i = 0; i < disp->gif.count; i++) {
                MarkeeGifLayer *L = &disp->gif.layers[i];
                if (L->gif) {
                    gif_blit_frame(L->gif, L->current_frame,
                                   disp->pixels, disp->width, disp->height);
                }
            }
        } else if (widget_active) {
            memcpy(disp->pixels, disp->widget.bg_pixels, disp->frame_bytes);
        } else if (scroll_active) {
            memcpy(disp->pixels, disp->scroll.bg_pixels, disp->frame_bytes);
        }

        if (all_gifs_done) {
            /* Bake final frames into scroll/widget background and free GIFs. */
            if (scroll_active && disp->scroll.bg_pixels) {
                memcpy(disp->scroll.bg_pixels, disp->pixels, disp->frame_bytes);
            }
            if (widget_active && disp->widget.bg_pixels) {
                memcpy(disp->widget.bg_pixels, disp->pixels, disp->frame_bytes);
            }
            display_stop_gif_unlocked(disp);
        }

        if (widget_active) {
            render_widget_unlocked(disp, time_sec);
        }

        if (scroll_active) {
            if (!disp->scroll.has_start_time) {
                disp->scroll.start_time = time_sec;
                disp->scroll.has_start_time = true;
            }
            double elapsed = time_sec - disp->scroll.start_time;
            if (elapsed < 0.0) elapsed = 0.0;

            int text_w = disp->scroll.text_w > 0 ? disp->scroll.text_w : 1;
            int region_x = disp->scroll.has_clip ? disp->scroll.clip_x : 0;
            int region_y = disp->scroll.has_clip ? disp->scroll.clip_y : 0;
            int region_w = disp->scroll.has_clip ? disp->scroll.clip_w : disp->width;
            int region_h = disp->scroll.has_clip ? disp->scroll.clip_h : disp->height;
            /* 64-bit math and an offset reduced mod span: user-supplied x/clip near INT_MAX
             * or weeks of scrolling cannot overflow. */
            int64_t span = (int64_t)region_w + text_w;
            double travelled = floor(elapsed * disp->scroll.speed);
            int64_t offset = (int64_t)fmod(travelled, (double)span);
            int64_t rel_start = (int64_t)disp->scroll.start_x - region_x;
            int64_t pos = ((rel_start - offset + text_w) % span + span) % span - text_w;
            bool finished = false;
            if (disp->scroll.loops > 0) {
                /* Rest (pos 0, left edge of the region) is first reached after travelling
                 * rel_start mod span; each further pass adds one span. */
                int64_t to_rest = (rel_start % span + span) % span;
                if (travelled >= (double)(to_rest + (int64_t)disp->scroll.loops * span)) {
                    pos = 0;
                    finished = true;
                }
            }
            int64_t draw_x64 = (int64_t)region_x + pos;
            int draw_x = draw_x64 > INT_MAX ? INT_MAX
                       : draw_x64 < INT_MIN ? INT_MIN : (int)draw_x64; /* clamped values are off-screen */

            MarkeeColor col = {disp->scroll.r, disp->scroll.g, disp->scroll.b};
            draw_render_text_buf_clipped(disp->pixels, disp->width, disp->height,
                                         draw_x, disp->scroll.y,
                                         disp->scroll.text, disp->scroll.font, col,
                                         region_x, region_y, region_w, region_h);
            if (finished) disp->scroll.active = false; /* the static text stays in pixels */
        }
    }

    pthread_mutex_unlock(&disp->lock);
}

static void display_tick_run(MarkeeDisplay *disp, double time_sec);

void display_tick(MarkeeDisplay *disp, double time_sec) {
    if (!disp || !disp->pixels) return;
    display_tick_run(disp, time_sec);
    pthread_mutex_lock(&disp->lock);
    disp->tick_done_time = time_sec;
    disp->has_tick_done = true;
    pthread_mutex_unlock(&disp->lock);
}

static double realtime_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

void display_set_fake_time(MarkeeDisplay *disp, bool enabled) {
    if (!disp) return;
    pthread_mutex_lock(&disp->lock);
    if (enabled && !disp->fake_time) {
        disp->fake_now = 0.0;
        disp->fake_wall_start = realtime_now();
    }
    disp->fake_time = enabled;
    pthread_mutex_unlock(&disp->lock);
}

bool display_fake_time_enabled(MarkeeDisplay *disp) {
    if (!disp) return false;
    pthread_mutex_lock(&disp->lock);
    bool on = disp->fake_time;
    pthread_mutex_unlock(&disp->lock);
    return on;
}

double display_clock(MarkeeDisplay *disp, double real_now) {
    if (!disp) return real_now;
    pthread_mutex_lock(&disp->lock);
    double t = disp->fake_time ? disp->fake_now : real_now;
    pthread_mutex_unlock(&disp->lock);
    return t;
}

double display_wall_clock(MarkeeDisplay *disp) {
    if (disp) {
        pthread_mutex_lock(&disp->lock);
        bool on = disp->fake_time;
        double t = disp->fake_wall_start + disp->fake_now;
        pthread_mutex_unlock(&disp->lock);
        if (on) return t;
    }
    return realtime_now();
}

bool display_advance_fake_time(MarkeeDisplay *disp, double sec, double *now_out) {
    if (!disp || !(sec >= 0.0)) return false;
    pthread_mutex_lock(&disp->lock);
    bool on = disp->fake_time;
    if (on) {
        disp->fake_now += sec;
        if (now_out) *now_out = disp->fake_now;
    }
    pthread_mutex_unlock(&disp->lock);
    return on;
}

bool display_wait_tick(MarkeeDisplay *disp, double t, double timeout_sec) {
    if (!disp) return false;
    struct timespec step = {.tv_sec = 0, .tv_nsec = 1000000L}; /* 1 ms */
    for (double waited = 0.0;; waited += 0.001) {
        pthread_mutex_lock(&disp->lock);
        bool done = disp->has_tick_done && disp->tick_done_time >= t;
        pthread_mutex_unlock(&disp->lock);
        if (done) return true;
        if (waited >= timeout_sec) return false;
        nanosleep(&step, NULL);
    }
}

static void display_tick_run(MarkeeDisplay *disp, double time_sec) {

    pthread_mutex_lock(&disp->lock);
    if (!disp->has_tick_time) {
        disp->has_tick_time = true;
        disp->last_activity_time = time_sec;
    }
    disp->last_tick_time = time_sec;

    if (disp->notify.active) {
        if (!disp->notify.has_start_time) {
            disp->notify.start_time = time_sec;
            disp->notify.has_start_time = true;
        } else if ((time_sec - disp->notify.start_time) >= disp->notify.duration_sec) {
            display_notify_restore_unlocked(disp);
        }
    }
    if (disp->clear_after_active) {
        if (!disp->clear_after_has_start_time) {
            disp->clear_after_start_time = time_sec;
            disp->clear_after_has_start_time = true;
        } else if ((time_sec - disp->clear_after_start_time) >= disp->clear_after_sec) {
            stop_active_unlocked(disp);
            memset(disp->pixels, 0, disp->frame_bytes);
            disp->demo_active = false;
        }
    }
    if (disp->trans.type != MARKEE_TRANS_NONE) {
        if (!disp->trans.has_start_time) {
            disp->trans.start_time = time_sec;
            disp->trans.has_start_time = true;
        } else if ((time_sec - disp->trans.start_time) >= disp->trans.duration_sec) {
            disp->trans.type = MARKEE_TRANS_NONE;
            disp->trans.has_start_time = false;
        }
    }
    pthread_mutex_unlock(&disp->lock);

    pthread_mutex_lock(&disp->lock);
    bool program_active = disp->demo_active;
    MarkeeProgramRender render = disp->program_render;
    pthread_mutex_unlock(&disp->lock);
    if (!program_active) {
        tick_animations(disp, time_sec);
        record_maybe_capture(disp, time_sec);
        return;
    }

    const int w = disp->width;
    const int h = disp->height;
    uint8_t *buf = disp->demo_buf;
    if (!buf) return;
    memset(buf, 0, disp->frame_bytes);

    if (render) {
        render(disp, buf, time_sec);
    } else if (w >= MARKEE_DEFAULT_WIDTH && h >= MARKEE_DEFAULT_HEIGHT) {
        for (int x = 0; x < w; x++) {
            float hue = (float)x * 4.5f - (float)time_sec * 45.0f;
            uint8_t r, g, b;
            hsv_to_rgb(hue, 0.90f, 0.22f, &r, &g, &b);
            put_px(buf, w, h, x, 0, r, g, b);
            put_px(buf, w, h, x, h - 1, r, g, b);
        }

        int ox = (w - MARKEE_DEFAULT_WIDTH) / 2;
        int oy = (h - MARKEE_DEFAULT_HEIGHT) / 2;

        float pulse = 0.60f + 0.40f * sinf((float)time_sec * 3.5f);
        uint8_t or_r = (uint8_t)(255.0f * pulse);
        uint8_t or_g = (uint8_t)(92.0f * pulse);
        uint8_t or_b = (uint8_t)(16.0f * pulse);
        for (int y = 6; y <= 9; y++) {
            for (int x = 4; x <= 7; x++) {
                bool corner = (x == 4 || x == 7) && (y == 6 || y == 9);
                if (!corner) {
                    put_px(buf, w, h, ox + x, oy + y, or_r, or_g, or_b);
                }
            }
        }

        MarkeeColor white = {248, 244, 236};
        draw_render_text_buf(buf, w, h, ox + 12, oy + 4, "MARKEE", "6x8", white);

        for (int i = 0; i < 6; i++) {
            int bx = ox + 52 + i * 3;
            float wave = 0.5f + 0.5f * sinf((float)time_sec * (3.2f + (float)i * 0.55f) + (float)i * 1.1f);
            int bar_h = 2 + (int)(wave * 9.0f);
            for (int k = 0; k < bar_h; k++) {
                int y = oy + 12 - k;
                float hue = 18.0f + (float)i * 42.0f + (float)k * 10.0f + (float)time_sec * 30.0f;
                uint8_t r, g, b;
                hsv_to_rgb(hue, 0.92f, 0.92f, &r, &g, &b);
                put_px(buf, w, h, bx, y, r, g, b);
                put_px(buf, w, h, bx + 1, y, r, g, b);
            }
        }
    } else {
        for (int y = 0; y < h; y++) {
            for (int x = 0; x < w; x++) {
                float hue = (float)x * (240.0f / (float)(w > 1 ? w : 1)) +
                            (float)y * (120.0f / (float)(h > 1 ? h : 1)) -
                            (float)time_sec * 60.0f;
                float val = 0.35f + 0.55f * (0.5f + 0.5f * sinf((float)x * 0.35f - (float)y * 0.35f + (float)time_sec * 3.0f));
                uint8_t r, g, b;
                hsv_to_rgb(hue, 0.90f, val, &r, &g, &b);
                put_px(buf, w, h, x, y, r, g, b);
            }
        }
    }

    pthread_mutex_lock(&disp->lock);
    if (disp->demo_active && disp->program_render == render) {
        memcpy(disp->pixels, buf, disp->frame_bytes);
    }
    pthread_mutex_unlock(&disp->lock);
    record_maybe_capture(disp, time_sec);
}
