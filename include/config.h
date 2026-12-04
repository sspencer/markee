#ifndef MARKEE_CONFIG_H
#define MARKEE_CONFIG_H

/* Default hardware display specification (BUSY Bar front matrix) */
#define MARKEE_DEFAULT_WIDTH         72
#define MARKEE_DEFAULT_HEIGHT        16
#define MARKEE_MIN_DIM               1
#define MARKEE_MAX_DIM               1024
#define MARKEE_CHANNELS              3
#define MARKEE_REFRESH_HZ            60

/* Default frame byte size (72x16 RGB24) */
#define MARKEE_FRAME_BYTES           (MARKEE_DEFAULT_WIDTH * MARKEE_DEFAULT_HEIGHT * MARKEE_CHANNELS)

/* Target physical width of the default 72x16 LED matrix on screen (inches) */
#define MARKEE_MATRIX_WIDTH_INCHES   6.35f
#define MARKEE_MM_PER_INCH           25.4f

/* Zoom limits */
#define MARKEE_DEFAULT_ZOOM          1.0f
#define MARKEE_MIN_ZOOM              0.1f
#define MARKEE_MAX_ZOOM              10.0f

/* Reference widths (mm) that set the enclosure's bezel thickness:
 *   Body:   168.6 mm wide
 *   Matrix: 158.4 mm wide (72 columns @ 2.2 mm pitch)
 * The same bezel is used on all four sides (see renderer_compute_layout). */
#define MARKEE_REF_MATRIX_W_MM       158.4f
#define MARKEE_REF_BODY_W_MM         168.6f

/* Fallback logical DPI if monitor EDID physical width is unavailable */
#define MARKEE_DEFAULT_DPI           110.0f
#define MARKEE_MIN_VALID_DPI         72.0f
#define MARKEE_MAX_VALID_DPI         240.0f

/* Embedded HTTP/TCP API server defaults */
#define MARKEE_DEFAULT_HOST          "127.0.0.1"
#define MARKEE_DEFAULT_PORT          7433
#define MARKEE_SCROLL_MAX_LOOPS      1000
#define MARKEE_SCROLL_MAX_SPEED      1000.0 /* px/s; far beyond readable on a 72 px display */
#define MARKEE_MAX_BODY_BYTES        (1 * 1024 * 1024) /* 1 MiB max upload; a 72x16 frame is ~3.5 KB */
#define MARKEE_MAX_HEADER_BYTES      16384
#define MARKEE_MAX_CLIENTS           32
#define MARKEE_MAX_URL_LEN           65536             /* longest markee:// link accepted by POST /url */

#endif /* MARKEE_CONFIG_H */
