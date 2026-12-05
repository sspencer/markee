#ifndef MARKEE_PNG_CODEC_H
#define MARKEE_PNG_CODEC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Decode a PNG image from memory into a newly malloc()'d RGBA8 buffer (4 bytes/pixel).
 * Caller must release *out_rgba with free(). */
bool png_decode_rgba(const uint8_t *png_data, size_t png_len,
                     uint8_t **out_rgba, int *out_w, int *out_h);

/* Decode a PNG image from memory into a newly malloc()'d RGB8 buffer (3 bytes/pixel).
 * Caller must release *out_rgb with free(). */
bool png_decode_rgb(const uint8_t *png_data, size_t png_len,
                    uint8_t **out_rgb, int *out_w, int *out_h);

/* Encode a tightly packed RGB8 (channels=3) or RGBA8 (channels=4) pixel buffer
 * into a newly malloc()'d PNG byte buffer. Caller must release *out_png with free(). */
bool png_encode(const uint8_t *pixels, int width, int height, int channels,
                uint8_t **out_png, size_t *out_len);

#endif /* MARKEE_PNG_CODEC_H */
