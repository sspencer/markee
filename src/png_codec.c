#define _POSIX_C_SOURCE 200809L

#include "png_codec.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

#if defined(__clang__) || defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#if defined(__clang__)
#pragma GCC diagnostic ignored "-Wcomma"
#endif
#endif

#define STBI_ONLY_PNG
#define STBI_NO_STDIO
#define STBI_NO_LINEAR
#define STBI_NO_HDR
#define STBI_NO_GIF /* STBI_ONLY_PNG alone still declares the GIF loader; gcc flags it */
#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"

/* No STBI_WRITE_NO_STDIO: it leaves stbi_write_hdr_to_func declared static but undefined (gcc -Werror). */
#define STB_IMAGE_WRITE_STATIC
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

#if defined(__clang__) || defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

static bool png_decode_channels(const uint8_t *png_data, size_t png_len, int req_comp,
                                uint8_t **out_pixels, int *out_w, int *out_h) {
    if (out_pixels) *out_pixels = NULL;
    if (out_w) *out_w = 0;
    if (out_h) *out_h = 0;
    if (!png_data || png_len == 0 || png_len > (size_t)INT_MAX ||
        !out_pixels || !out_w || !out_h) {
        return false;
    }

    int w = 0, h = 0, comp = 0;
    unsigned char *px = stbi_load_from_memory(png_data, (int)png_len, &w, &h, &comp, req_comp);
    if (!px || w <= 0 || h <= 0) {
        if (px) stbi_image_free(px);
        return false;
    }

    *out_pixels = (uint8_t *)px;
    *out_w = w;
    *out_h = h;
    return true;
}

bool png_decode_rgba(const uint8_t *png_data, size_t png_len,
                     uint8_t **out_rgba, int *out_w, int *out_h) {
    return png_decode_channels(png_data, png_len, 4, out_rgba, out_w, out_h);
}

bool png_decode_rgb(const uint8_t *png_data, size_t png_len,
                    uint8_t **out_rgb, int *out_w, int *out_h) {
    return png_decode_channels(png_data, png_len, 3, out_rgb, out_w, out_h);
}

typedef struct {
    uint8_t *data;
    size_t len;
    size_t cap;
    bool oom;
} PngWriteBuf;

static void png_write_cb(void *context, void *data, int size) {
    PngWriteBuf *buf = (PngWriteBuf *)context;
    if (!buf || buf->oom || !data || size <= 0) return;

    size_t add = (size_t)size;
    if (add > SIZE_MAX - buf->len) {
        buf->oom = true;
        return;
    }
    size_t need = buf->len + add;
    if (need > buf->cap) {
        size_t next_cap = buf->cap ? buf->cap : 1024U;
        while (next_cap < need) {
            if (next_cap > SIZE_MAX / 2U) {
                next_cap = need;
                break;
            }
            next_cap *= 2U;
        }
        uint8_t *p = realloc(buf->data, next_cap);
        if (!p) {
            buf->oom = true;
            return;
        }
        buf->data = p;
        buf->cap = next_cap;
    }
    memcpy(buf->data + buf->len, data, add);
    buf->len += add;
}

bool png_encode(const uint8_t *pixels, int width, int height, int channels,
                uint8_t **out_png, size_t *out_len) {
    if (out_png) *out_png = NULL;
    if (out_len) *out_len = 0;
    if (!pixels || width <= 0 || height <= 0 || (channels != 3 && channels != 4) ||
        !out_png || !out_len) {
        return false;
    }
    if ((size_t)width > (size_t)INT_MAX / (size_t)channels) {
        return false;
    }

    PngWriteBuf buf = {0};
    int ok = stbi_write_png_to_func(png_write_cb, &buf, width, height, channels,
                                    pixels, width * channels);
    if (!ok || buf.oom || !buf.data || buf.len == 0) {
        free(buf.data);
        return false;
    }

    *out_png = buf.data;
    *out_len = buf.len;
    return true;
}
