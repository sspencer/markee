#define _POSIX_C_SOURCE 200809L
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#endif

#include <arpa/inet.h>
#include <assert.h>
#include <math.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "activity.h"
#include "appq.h"
#include "audio.h"
#include "cli.h"
#include "config.h"
#include "display.h"
#include "draw.h"
#include "gif.h"
#include "hooks.h"
#include "ini.h"
#include "ipc.h"
#include "json.h"
#include "keychain.h"
#include "mdns.h"
#include "png_codec.h"
#include "programs.h"
#include "renderer.h"
#include "server.h"
#include "url.h"

typedef struct {
    int status;
    char content_type[128];
    uint8_t *body;
    size_t body_len;
} HttpResp;

static int connect_local(uint16_t port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(fd >= 0);
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    assert(inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr) == 1);
    assert(connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    return fd;
}

static void send_all(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    while (len > 0) {
        ssize_t n = send(fd, p, len, 0);
        assert(n > 0);
        p += (size_t)n;
        len -= (size_t)n;
    }
}

static HttpResp do_request_on_fd(int fd, const char *method, const char *path,
                                 const char *content_type, const void *body, size_t body_len,
                                 bool keep_alive) {
    char req_hdr[512];
    int hlen = snprintf(req_hdr, sizeof(req_hdr),
                        "%s %s HTTP/1.1\r\n"
                        "Host: 127.0.0.1\r\n"
                        "Content-Type: %s\r\n"
                        "Content-Length: %zu\r\n"
                        "Connection: %s\r\n"
                        "\r\n",
                        method, path,
                        content_type ? content_type : "application/octet-stream",
                        body_len,
                        keep_alive ? "keep-alive" : "close");
    assert(hlen > 0 && (size_t)hlen < sizeof(req_hdr));
    send_all(fd, req_hdr, (size_t)hlen);
    if (body && body_len > 0) {
        send_all(fd, body, body_len);
    }

    size_t cap = 65536;
    uint8_t *raw = malloc(cap);
    assert(raw != NULL);
    size_t got = 0;
    uint8_t *hdr_end = NULL;

    while (!hdr_end) {
        if (got == cap) {
            cap *= 2;
            raw = realloc(raw, cap);
            assert(raw != NULL);
        }
        ssize_t n = recv(fd, raw + got, cap - got, 0);
        assert(n > 0);
        got += (size_t)n;
        for (size_t i = 0; i + 3 < got; i++) {
            if (raw[i] == '\r' && raw[i + 1] == '\n' &&
                raw[i + 2] == '\r' && raw[i + 3] == '\n') {
                hdr_end = raw + i + 4;
                break;
            }
        }
    }

    size_t header_len = (size_t)(hdr_end - raw);
    char *hdr_str = malloc(header_len + 1);
    assert(hdr_str != NULL);
    memcpy(hdr_str, raw, header_len);
    hdr_str[header_len] = '\0';

    HttpResp resp;
    memset(&resp, 0, sizeof(resp));
    assert(sscanf(hdr_str, "HTTP/1.1 %d", &resp.status) == 1);

    size_t clen = 0;
    const char *cl = strstr(hdr_str, "Content-Length:");
    if (cl) {
        clen = (size_t)strtoul(cl + 15, NULL, 10);
    }
    const char *ct = strstr(hdr_str, "Content-Type:");
    if (ct) {
        ct += 13;
        while (*ct == ' ') ct++;
        const char *eol = strstr(ct, "\r\n");
        size_t ctlen = eol ? (size_t)(eol - ct) : strlen(ct);
        if (ctlen >= sizeof(resp.content_type)) ctlen = sizeof(resp.content_type) - 1;
        memcpy(resp.content_type, ct, ctlen);
        resp.content_type[ctlen] = '\0';
    }
    free(hdr_str);

    size_t already = got - header_len;
    resp.body = malloc(clen + 1);
    assert(resp.body != NULL);
    if (already > 0) {
        size_t copy = already > clen ? clen : already;
        memcpy(resp.body, hdr_end, copy);
        already = copy;
    }
    while (already < clen) {
        ssize_t n = recv(fd, resp.body + already, clen - already, 0);
        assert(n > 0);
        already += (size_t)n;
    }
    resp.body[clen] = '\0';
    resp.body_len = clen;
    free(raw);
    return resp;
}

static HttpResp do_request(uint16_t port, const char *method, const char *path,
                           const char *content_type, const void *body, size_t body_len) {
    int fd = connect_local(port);
    HttpResp r = do_request_on_fd(fd, method, path, content_type, body, body_len, false);
    close(fd);
    return r;
}

static void test_layout_sizing(void) {
    /* Default 72x16 @ zoom=1.0, square pixels matches 6.35" physical matrix width */
    MarkeeLayout L = renderer_compute_layout(72, 16, 1.0f, MARKEE_PIXEL_SQUARE, 0.0f, 1512, 302);
    float inches = L.matrix_w / L.dpi;
    assert(fabsf(inches - MARKEE_MATRIX_WIDTH_INCHES) < 0.01f);
    assert(L.body_w > L.matrix_w);
    assert(L.body_h > L.matrix_h);
    assert(L.pixel_shape == MARKEE_PIXEL_SQUARE);

    /* Circle pixel mode preserves identical layout geometry */
    MarkeeLayout Lc = renderer_compute_layout(72, 16, 1.0f, MARKEE_PIXEL_CIRCLE, 0.0f, 1512, 302);
    assert(Lc.pixel_shape == MARKEE_PIXEL_CIRCLE);
    assert(fabsf(Lc.matrix_w - L.matrix_w) < 0.001f);
    assert(fabsf(Lc.matrix_h - L.matrix_h) < 0.001f);

    /* Every pixel style parses from its own name, case-insensitively */
    for (int s = 0; s < MARKEE_PIXEL_COUNT; s++) {
        MarkeePixelShape ps;
        const char *name = renderer_pixel_shape_name((MarkeePixelShape)s);
        assert(renderer_parse_pixel_shape(name, &ps) && ps == (MarkeePixelShape)s);
        MarkeeLayout Ls = renderer_compute_layout(72, 16, 1.0f, ps, 0.0f, 1512, 302);
        assert(fabsf(Ls.matrix_w - L.matrix_w) < 0.001f);
    }
    /* Filament fade: moves toward the target without overshoot, faster up than down */
    assert(renderer_fade_step(0.3f, 1.0f, 0.0f, 0.05f, 0.18f) == 0.3f);
    float up = renderer_fade_step(0.0f, 1.0f, 0.05f, 0.05f, 0.18f);
    float down = 1.0f - renderer_fade_step(1.0f, 0.0f, 0.05f, 0.05f, 0.18f);
    assert(up > 0.6f && up < 0.65f);
    assert(down > 0.0f && down < up);
    assert(renderer_fade_step(0.0f, 1.0f, 10.0f, 0.05f, 0.18f) <= 1.0f);
    assert(renderer_fade_step(0.2f, 0.7f, 0.01f, 0.0f, 0.0f) == 0.7f);
    MarkeePixelShape bad;
    assert(renderer_parse_pixel_shape("CIRCLE", &bad) && bad == MARKEE_PIXEL_CIRCLE);
    assert(!renderer_parse_pixel_shape("hexagon", &bad));
    assert(!renderer_parse_pixel_shape(NULL, &bad));

    /* Zoom scaling: 2.0x doubles matrix, cell pitch, and body dimensions */
    MarkeeLayout Lz2 = renderer_compute_layout(72, 16, 2.0f, MARKEE_PIXEL_SQUARE, 0.0f, 1512, 302);
    assert(fabsf(Lz2.matrix_w - L.matrix_w * 2.0f) < 0.01f);
    assert(fabsf(Lz2.matrix_h - L.matrix_h * 2.0f) < 0.01f);
    assert(fabsf(Lz2.cell_pitch - L.cell_pitch * 2.0f) < 0.01f);
    assert(fabsf(Lz2.body_w - L.body_w * 2.0f) < 0.01f);
    assert(fabsf(Lz2.body_h - L.body_h * 2.0f) < 0.01f);

    /* Custom resolution preserves LED pitch and scales active matrix proportionally */
    MarkeeLayout L144 = renderer_compute_layout(144, 32, 1.0f, MARKEE_PIXEL_SQUARE, 0.0f, 1512, 302);
    assert(fabsf(L144.cell_pitch - L.cell_pitch) < 0.001f);
    assert(fabsf(L144.matrix_w - L.matrix_w * 2.0f) < 0.01f);
    assert(fabsf(L144.matrix_h - L.matrix_h * 2.0f) < 0.01f);

    /* 144x32 @ zoom=0.5 fits back to 6.35" wide */
    MarkeeLayout L144_half = renderer_compute_layout(144, 32, 0.5f, MARKEE_PIXEL_CIRCLE, 0.0f, 1512, 302);
    assert(fabsf(L144_half.matrix_w - L.matrix_w) < 0.01f);

    /* Fallback when physical width is unavailable */
    MarkeeLayout L2 = renderer_compute_layout(72, 16, 1.0f, MARKEE_PIXEL_SQUARE, 0.0f, 1920, 0);
    assert(fabsf(L2.dpi - MARKEE_DEFAULT_DPI) < 0.01f);
    assert(fabsf(L2.matrix_w / L2.dpi - MARKEE_MATRIX_WIDTH_INCHES) < 0.01f);

    /* Borderless layout trims unused top desk margin while preserving internal geometry */
    MarkeeLayout Lb = L;
    Lb.borderless = true;
    renderer_apply_borderless_margins(&Lb);
    assert(Lb.body_y <= 1.01f);
    assert(Lb.window_h < L.window_h);
    assert(fabsf((Lb.matrix_x - Lb.body_x) - (L.matrix_x - L.body_x)) < 0.01f);
    assert(fabsf((Lb.matrix_y - Lb.body_y) - (L.matrix_y - L.body_y)) < 0.01f);

    /* Manual DPI override */
    MarkeeLayout L3 = renderer_compute_layout(72, 16, 1.0f, MARKEE_PIXEL_SQUARE, 144.0f, 1920, 500);
    assert(fabsf(L3.dpi - 144.0f) < 0.01f);
    assert(fabsf(L3.matrix_w - 6.35f * 144.0f) < 0.01f);

    /* Compass, anchor, and unified --position parsing & window placement */
    MarkeeWindowCorner c;
    assert(renderer_parse_corner("center", &c) && c == MARKEE_CORNER_CENTER);
    assert(renderer_parse_corner("middle", &c) && c == MARKEE_CORNER_CENTER);
    assert(renderer_parse_corner("c", &c) && c == MARKEE_CORNER_CENTER);
    assert(renderer_parse_corner("NW", &c) && c == MARKEE_CORNER_TOP_LEFT);
    assert(renderer_parse_corner("northwest", &c) && c == MARKEE_CORNER_TOP_LEFT);
    assert(renderer_parse_corner("top-right", &c) && c == MARKEE_CORNER_TOP_RIGHT);
    assert(renderer_parse_corner("NE", &c) && c == MARKEE_CORNER_TOP_RIGHT);
    assert(renderer_parse_corner("TR", &c) && c == MARKEE_CORNER_TOP_RIGHT);
    assert(renderer_parse_corner("bottom-left", &c) && c == MARKEE_CORNER_BOTTOM_LEFT);
    assert(renderer_parse_corner("sw", &c) && c == MARKEE_CORNER_BOTTOM_LEFT);
    assert(renderer_parse_corner("br", &c) && c == MARKEE_CORNER_BOTTOM_RIGHT);
    assert(renderer_parse_corner("SE", &c) && c == MARKEE_CORNER_BOTTOM_RIGHT);
    assert(renderer_parse_corner("N", &c) && c == MARKEE_CORNER_TOP);
    assert(renderer_parse_corner("top", &c) && c == MARKEE_CORNER_TOP);
    assert(renderer_parse_corner("S", &c) && c == MARKEE_CORNER_BOTTOM);
    assert(renderer_parse_corner("bottom", &c) && c == MARKEE_CORNER_BOTTOM);
    assert(renderer_parse_corner("W", &c) && c == MARKEE_CORNER_LEFT);
    assert(renderer_parse_corner("left", &c) && c == MARKEE_CORNER_LEFT);
    assert(renderer_parse_corner("middle-left", &c) && c == MARKEE_CORNER_LEFT);
    assert(renderer_parse_corner("E", &c) && c == MARKEE_CORNER_RIGHT);
    assert(renderer_parse_corner("right", &c) && c == MARKEE_CORNER_RIGHT);
    assert(renderer_parse_corner("center-right", &c) && c == MARKEE_CORNER_RIGHT);
    assert(!renderer_parse_corner("upward", &c));

    int wx = -1, wy = -1;
    MarkeeWindowOpts opts = {0};
    assert(renderer_parse_position("NE", &opts) && !opts.has_position && opts.corner == MARKEE_CORNER_TOP_RIGHT);
    renderer_compute_window_position(1920, 1080, 600, 160, &opts, &wx, &wy);
    assert(wx == 1920 - 600 - 24 && wy == 48);

    assert(renderer_parse_position("sw", &opts) && !opts.has_position && opts.corner == MARKEE_CORNER_BOTTOM_LEFT);
    renderer_compute_window_position(1920, 1080, 600, 160, &opts, &wx, &wy);
    assert(wx == 24 && wy == 1080 - 160 - 64);

    /* Cardinal midpoints: N (horizontal center, top), S (horizontal center, bottom),
     * W (left, vertical center), E (right, vertical center) */
    assert(renderer_parse_position("N", &opts) && opts.corner == MARKEE_CORNER_TOP);
    renderer_compute_window_position(1920, 1080, 600, 160, &opts, &wx, &wy);
    assert(wx == (1920 - 600) / 2 && wy == 48);

    assert(renderer_parse_position("W", &opts) && opts.corner == MARKEE_CORNER_LEFT);
    renderer_compute_window_position(1920, 1080, 600, 160, &opts, &wx, &wy);
    assert(wx == 24 && wy == (1080 - 160) / 2);

    assert(renderer_parse_position("E", &opts) && opts.corner == MARKEE_CORNER_RIGHT);
    renderer_compute_window_position(1920, 1080, 600, 160, &opts, &wx, &wy);
    assert(wx == 1920 - 600 - 24 && wy == (1080 - 160) / 2);

    /* Explicit X,Y and mixed center coordinates */
    assert(renderer_parse_position("120,340", &opts) && opts.has_position && !opts.center_x && !opts.center_y);
    renderer_compute_window_position(1920, 1080, 600, 160, &opts, &wx, &wy);
    assert(wx == 120 && wy == 340);

    assert(renderer_parse_position("center,80", &opts) && opts.has_position && opts.center_x && !opts.center_y);
    renderer_compute_window_position(1920, 1080, 600, 160, &opts, &wx, &wy);
    assert(wx == (1920 - 600) / 2 && wy == 80);

    assert(renderer_parse_position("40,center", &opts) && opts.has_position && !opts.center_x && opts.center_y);
    renderer_compute_window_position(1920, 1080, 600, 160, &opts, &wx, &wy);
    assert(wx == 40 && wy == (1080 - 160) / 2);

    /* Negative X,Y inset from right/bottom edges (including -0 flush and center combos) */
    assert(renderer_parse_position("-10,10", &opts) && opts.has_position && opts.from_right && !opts.from_bottom);
    renderer_compute_window_position(1920, 1080, 600, 160, &opts, &wx, &wy);
    assert(wx == 1920 - 600 - 10 && wy == 10);

    assert(renderer_parse_position("15,-20", &opts) && opts.has_position && !opts.from_right && opts.from_bottom);
    renderer_compute_window_position(1920, 1080, 600, 160, &opts, &wx, &wy);
    assert(wx == 15 && wy == 1080 - 160 - 20);

    assert(renderer_parse_position("-0,-0", &opts) && opts.has_position && opts.from_right && opts.from_bottom);
    renderer_compute_window_position(1920, 1080, 600, 160, &opts, &wx, &wy);
    assert(wx == 1920 - 600 && wy == 1080 - 160);

    assert(renderer_parse_position("center,-25", &opts) && opts.has_position && opts.center_x && opts.from_bottom);
    renderer_compute_window_position(1920, 1080, 600, 160, &opts, &wx, &wy);
    assert(wx == (1920 - 600) / 2 && wy == 1080 - 160 - 25);

    assert(!renderer_parse_position("120,340,5", &opts));
    assert(!renderer_parse_position("bogus", &opts));

    /* Enclosure case themes */
    MarkeeCaseTheme th;
    assert(renderer_parse_case_theme("white", &th) && th == MARKEE_CASE_WHITE);
    assert(renderer_parse_case_theme("charcoal", &th) && th == MARKEE_CASE_CHARCOAL);
    assert(renderer_parse_case_theme("dark", &th) && th == MARKEE_CASE_CHARCOAL);
    assert(renderer_parse_case_theme("orange", &th) && th == MARKEE_CASE_ORANGE);
    assert(renderer_parse_case_theme("retro", &th) && th == MARKEE_CASE_RETRO);
    assert(renderer_parse_case_theme("beige", &th) && th == MARKEE_CASE_RETRO);
    assert(renderer_parse_case_theme("auto", &th) && th == MARKEE_CASE_AUTO);
    assert(renderer_parse_case_theme("system", &th) && th == MARKEE_CASE_AUTO);
    assert(strcmp(renderer_case_theme_name(MARKEE_CASE_AUTO), "auto") == 0);
    assert(!renderer_parse_case_theme("neon", &th));

    MarkeeLayerShell ls = MARKEE_LAYER_TOP;
    assert(renderer_parse_layer_shell("off", &ls) && ls == MARKEE_LAYER_OFF);
    assert(renderer_parse_layer_shell("true", &ls) && ls == MARKEE_LAYER_BOTTOM);
    assert(renderer_parse_layer_shell("Background", &ls) && ls == MARKEE_LAYER_BACKGROUND);
    assert(renderer_parse_layer_shell("overlay", &ls) && ls == MARKEE_LAYER_OVERLAY);
    assert(!renderer_parse_layer_shell("sideways", &ls) && ls == MARKEE_LAYER_OVERLAY);
    assert(strcmp(renderer_layer_shell_name(MARKEE_LAYER_TOP), "top") == 0);

    /* Corner-drag resize zoom: preserves aspect ratio & pixel count, clamps to min/max */
    MarkeeLayout base = renderer_compute_layout(72, 16, 1.0f, MARKEE_PIXEL_SQUARE, 110.0f, 0, 0);
    float z_grow = renderer_compute_resize_zoom(base.body_w, base.body_h,
                                                base.body_w * 1.5f, base.body_h * 1.5f);
    assert(fabsf(z_grow - 1.50f) < 0.001f);
    MarkeeLayout grown = renderer_compute_layout(base.width, base.height, z_grow,
                                                 base.pixel_shape, base.dpi, 0, 0);
    assert(grown.width == base.width && grown.height == base.height);
    assert(fabsf((grown.body_w / grown.body_h) - (base.body_w / base.body_h)) < 0.001f);
    assert(fabsf(renderer_compute_resize_zoom(base.body_w, base.body_h, -50.0f, -50.0f) - MARKEE_MIN_ZOOM) < 0.001f);
    assert(fabsf(renderer_compute_resize_zoom(base.body_w, base.body_h,
                                              base.body_w * 50.0f, base.body_h * 50.0f) - MARKEE_MAX_ZOOM) < 0.001f);
    assert(strcmp(renderer_case_theme_name(MARKEE_CASE_ORANGE), "orange") == 0);

    printf("[PASS] layout physical sizing, zoom, pixel shape, custom resolution, placement, and case themes\n");
}

static void test_display_and_png_roundtrip(void) {
    MarkeeDisplay disp;
    assert(display_init(&disp, 72, 16, false));

    uint8_t pattern[MARKEE_FRAME_BYTES];
    for (int y = 0; y < 16; y++) {
        for (int x = 0; x < 72; x++) {
            size_t idx = (size_t)(y * 72 + x) * 3;
            pattern[idx + 0] = (uint8_t)((x * 3 + y * 5) & 0xFF);
            pattern[idx + 1] = (uint8_t)((y * 16 + x) & 0xFF);
            pattern[idx + 2] = (uint8_t)((255 - x * 3) & 0xFF);
        }
    }
    assert(display_set_raw_rgb(&disp, pattern, sizeof(pattern), true) == MARKEE_OK);

    uint8_t *png = NULL;
    size_t png_len = 0;
    assert(display_encode_png(&disp, &png, &png_len) == MARKEE_OK);
    assert(png != NULL && png_len > 32);

    display_clear(&disp, true);
    int aw = 0, ah = 0;
    assert(display_load_png(&disp, png, png_len, &aw, &ah) == MARKEE_OK);
    assert(aw == 72 && ah == 16);

    uint8_t readback[MARKEE_FRAME_BYTES];
    assert(display_get_raw_rgb(&disp, readback, sizeof(readback)));
    assert(memcmp(pattern, readback, MARKEE_FRAME_BYTES) == 0);
    display_free_buffer(png);

    /* Reject a wrong-sized PNG (16x16 on 72x16 display) */
    uint8_t small_px[16 * 16 * 3];
    memset(small_px, 0x77, sizeof(small_px));
    uint8_t *small_png = NULL;
    size_t small_len = 0;
    assert(png_encode(small_px, 16, 16, 3, &small_png, &small_len));
    assert(small_png != NULL && small_len > 0);
    assert(display_load_png(&disp, small_png, small_len, &aw, &ah) == MARKEE_ERR_WRONG_DIMENSIONS);
    assert(aw == 16 && ah == 16);
    free(small_png);

    display_destroy(&disp);
    printf("[PASS] display framebuffer & lossless 24-bit PNG roundtrip\n");
}

static void test_http_socket_api(void) {
    MarkeeDisplay disp;
    assert(display_init(&disp, 72, 16, true));

    MarkeeServer *srv = server_start(&disp, "127.0.0.1", 0);
    assert(srv != NULL);
    uint16_t port = server_get_port(srv);
    assert(port > 0);

    /* 1. GET /info and GET /ui */
    HttpResp r = do_request(port, "GET", "/info", NULL, NULL, 0);
    assert(r.status == 200);
    assert(strstr((char *)r.body, "\"width\":72") != NULL);
    assert(strstr((char *)r.body, "\"height\":16") != NULL);
    assert(strstr((char *)r.body, "\"refresh_hz\":60") != NULL);
    assert(strstr((char *)r.body, "\"window\":null") != NULL);
    free(r.body);

    /* Window geometry published by the render loop shows up in /info */
    MarkeeWindowInfo wi = {.valid = true, .window_w = 1918, .window_h = 641, .x = -1920, .y = 25,
                           .zoom = 2.35f, .dpi = 110.0f, .detected_dpi = 0.0f, .borderless = true,
                           .monitor_w = 1920, .monitor_h = 720, .monitor_width_mm = 0};
    display_set_window_info(&disp, &wi);
    r = do_request(port, "GET", "/info", NULL, NULL, 0);
    assert(r.status == 200);
    assert(strstr((char *)r.body,
                  "\"window\":{\"window_w\":1918,\"window_h\":641,\"x\":-1920,\"y\":25,"
                  "\"zoom\":2.35,\"dpi\":110.0,\"detected_dpi\":null,\"borderless\":true,"
                  "\"monitor_w\":1920,\"monitor_h\":720,\"monitor_width_mm\":0,\"window_id\":null}") != NULL);
    free(r.body);
    wi.detected_dpi = renderer_detect_dpi(1920, 244);  /* 10.25" 1920x720 panel is ~244 mm wide */
    wi.window_id = 4242u;
    assert(wi.detected_dpi > 199.0f && wi.detected_dpi < 201.0f);
    assert(renderer_detect_dpi(1920, 0) == 0.0f);
    assert(renderer_detect_dpi(1920, 5000) == 0.0f);  /* implausible (<72 DPI) */
    display_set_window_info(&disp, &wi);
    r = do_request(port, "GET", "/info", NULL, NULL, 0);
    assert(strstr((char *)r.body, "\"detected_dpi\":199.9") != NULL);
    assert(strstr((char *)r.body, "\"window_id\":4242") != NULL);
    free(r.body);

    r = do_request(port, "GET", "/ui", NULL, NULL, 0);
    assert(r.status == 200);
    assert(strstr(r.content_type, "text/html") != NULL);
    assert(strstr((char *)r.body, "markee Studio") != NULL);
    free(r.body);

    /* 2. POST /fill?color=12abef then GET /pixel */
    r = do_request(port, "POST", "/fill?color=12abef", NULL, NULL, 0);
    assert(r.status == 200);
    free(r.body);

    r = do_request(port, "GET", "/pixel?x=35&y=7", NULL, NULL, 0);
    assert(r.status == 200);
    assert(strstr((char *)r.body, "\"hex\":\"#12abef\"") != NULL);
    free(r.body);

    /* 3. POST /pixel single pixel override */
    r = do_request(port, "POST", "/pixel?x=0&y=0&r=255&g=64&b=1", NULL, NULL, 0);
    assert(r.status == 200);
    free(r.body);

    /* 4. GET /frame -> PNG download */
    r = do_request(port, "GET", "/frame", NULL, NULL, 0);
    assert(r.status == 200);
    assert(strcmp(r.content_type, "image/png") == 0);
    assert(r.body_len > 32);
    uint8_t *saved_png = r.body;
    size_t saved_png_len = r.body_len;

    /* 4b. GET /frame?rendered=1 -> full window PNG from the software canvas (no GUI in tests) */
    {
        MarkeeWindowInfo saved_wi;
        display_get_window_info(&disp, &saved_wi);
        display_set_window_info(&disp, &(MarkeeWindowInfo){.pixel_shape = MARKEE_PIXEL_SQUARE});
        MarkeeLayout L = renderer_compute_layout(disp.width, disp.height, 0.0f, MARKEE_PIXEL_SQUARE, 0.0f, 0, 0);
        r = do_request(port, "GET", "/frame?rendered=1", NULL, NULL, 0);
        assert(r.status == 200);
        assert(strcmp(r.content_type, "image/png") == 0);
        uint8_t *rgba = NULL;
        int rw = 0, rh = 0;
        assert(png_decode_rgba(r.body, r.body_len, &rgba, &rw, &rh));
        assert(rw == L.window_w && rh == L.window_h);
        assert(rgba[3] == 255);  /* desk backdrop is opaque */
        /* LED (0,0) was set to 255,64,1 above: its center is red-dominant */
        int cx = (int)(L.matrix_x + L.cell_pitch * 0.5f), cy = (int)(L.matrix_y + L.cell_pitch * 0.5f);
        const uint8_t *c = &rgba[((size_t)cy * (size_t)rw + (size_t)cx) * 4];
        assert(c[0] > 120 && c[0] > c[1] + 40 && c[0] > c[2] + 40);
        free(rgba);
        free(r.body);

        /* Published render settings are honored: borderless gets a transparent corner */
        display_set_window_info(&disp, &(MarkeeWindowInfo){
            .zoom = 1.5f, .borderless = true, .pixel_shape = MARKEE_PIXEL_INCANDESCENT});
        L = renderer_compute_layout(disp.width, disp.height, 1.5f, MARKEE_PIXEL_INCANDESCENT, 0.0f, 0, 0);
        L.borderless = true;
        renderer_apply_borderless_margins(&L);
        r = do_request(port, "GET", "/api/frame?rendered=true", NULL, NULL, 0);
        assert(r.status == 200);
        assert(png_decode_rgba(r.body, r.body_len, &rgba, &rw, &rh));
        assert(rw == L.window_w && rh == L.window_h);
        assert(rgba[3] == 0);
        free(rgba);
        free(r.body);
        display_set_window_info(&disp, &saved_wi);

        r = do_request(port, "GET", "/frame?rendered=yes", NULL, NULL, 0);
        assert(r.status == 400);
        free(r.body);
        r = do_request(port, "GET", "/frame?rendered=1&format=raw", NULL, NULL, 0);
        assert(r.status == 400);
        free(r.body);
        r = do_request(port, "PATCH", "/frame.png?rendered=1", NULL, NULL, 0);
        assert(r.status == 405);
        free(r.body);
        r = do_request(port, "GET", "/frame?rendered=0", NULL, NULL, 0);
        assert(r.status == 200 && r.body_len == saved_png_len);
        free(r.body);
    }

    /* 5. POST /clear */
    r = do_request(port, "POST", "/clear", NULL, NULL, 0);
    assert(r.status == 200);
    free(r.body);

    uint8_t pr = 1, pg = 1, pb = 1;
    assert(display_get_pixel(&disp, 0, 0, &pr, &pg, &pb) == MARKEE_OK);
    assert(pr == 0 && pg == 0 && pb == 0);

    /* 6. POST /frame with PNG -> verify pixel restoration */
    r = do_request(port, "POST", "/frame", "image/png", saved_png, saved_png_len);
    assert(r.status == 200);
    free(r.body);
    free(saved_png);

    assert(display_get_pixel(&disp, 0, 0, &pr, &pg, &pb) == MARKEE_OK);
    assert(pr == 255 && pg == 64 && pb == 1);
    assert(display_get_pixel(&disp, 35, 7, &pr, &pg, &pb) == MARKEE_OK);
    assert(pr == 0x12 && pg == 0xab && pb == 0xef);

    /* 7. Keep-alive persistent socket: raw RGB upload + readback + brightness */
    int kfd = connect_local(port);
    uint8_t raw_in[MARKEE_FRAME_BYTES];
    for (size_t i = 0; i < MARKEE_FRAME_BYTES; i++) {
        raw_in[i] = (uint8_t)((i * 37) & 0xFF);
    }

    r = do_request_on_fd(kfd, "PUT", "/frame.rgb", "application/octet-stream",
                         raw_in, sizeof(raw_in), true);
    assert(r.status == 200);
    free(r.body);

    r = do_request_on_fd(kfd, "GET", "/frame?format=raw", NULL, NULL, 0, true);
    assert(r.status == 200);
    assert(r.body_len == MARKEE_FRAME_BYTES);
    assert(memcmp(raw_in, r.body, MARKEE_FRAME_BYTES) == 0);
    free(r.body);

    r = do_request_on_fd(kfd, "POST", "/brightness?value=65", NULL, NULL, 0, false);
    assert(r.status == 200);
    assert(display_get_brightness(&disp) == 65);
    free(r.body);
    close(kfd);

    /* 8. Invalid payload rejected cleanly with 400 */
    const char *bad = "not a png";
    r = do_request(port, "POST", "/frame", "image/png", bad, strlen(bad));
    assert(r.status == 400);
    free(r.body);

    server_stop(srv);
    display_destroy(&disp);
    printf("[PASS] HTTP/TCP socket API (72x16 PNG I/O, raw RGB24, keep-alive)\n");
}

static void test_custom_resolution_api(void) {
    MarkeeDisplay disp;
    assert(display_init(&disp, 32, 8, true));
    display_tick(&disp, 0.5);

    MarkeeServer *srv = server_start(&disp, "127.0.0.1", 0);
    assert(srv != NULL);
    uint16_t port = server_get_port(srv);

    /* GET /info reports 32x8 and 768 raw bytes */
    HttpResp r = do_request(port, "GET", "/info", NULL, NULL, 0);
    assert(r.status == 200);
    assert(strstr((char *)r.body, "\"width\":32") != NULL);
    assert(strstr((char *)r.body, "\"height\":8") != NULL);
    assert(strstr((char *)r.body, "\"raw_frame_bytes\":768") != NULL);
    free(r.body);

    /* Out-of-bounds pixel rejected (32 >= 32) */
    r = do_request(port, "POST", "/pixel?x=32&y=0&color=ffffff", NULL, NULL, 0);
    assert(r.status == 400);
    free(r.body);

    /* Raw 32x8 RGB upload + PNG download + PNG re-upload roundtrip */
    uint8_t raw[32 * 8 * 3];
    for (size_t i = 0; i < sizeof(raw); i++) raw[i] = (uint8_t)((i * 19 + 7) & 0xFF);

    r = do_request(port, "PUT", "/frame.rgb", "application/octet-stream", raw, sizeof(raw));
    assert(r.status == 200);
    assert(strstr((char *)r.body, "\"width\":32,\"height\":8") != NULL);
    free(r.body);

    r = do_request(port, "GET", "/frame", NULL, NULL, 0);
    assert(r.status == 200);
    assert(strcmp(r.content_type, "image/png") == 0);
    uint8_t *png32x8 = r.body;
    size_t png32x8_len = r.body_len;

    r = do_request(port, "POST", "/clear", NULL, NULL, 0);
    assert(r.status == 200);
    free(r.body);

    r = do_request(port, "POST", "/frame", "image/png", png32x8, png32x8_len);
    assert(r.status == 200);
    free(r.body);
    free(png32x8);

    uint8_t readback[32 * 8 * 3];
    assert(display_get_raw_rgb(&disp, readback, sizeof(readback)));
    assert(memcmp(raw, readback, sizeof(raw)) == 0);

    server_stop(srv);
    display_destroy(&disp);
    printf("[PASS] custom resolution (32x8) API & PNG roundtrip\n");
}

static void test_draw_api(void) {
    MarkeeDisplay disp;
    assert(display_init(&disp, 72, 16, false));

    MarkeeServer *srv = server_start(&disp, "127.0.0.1", 0);
    assert(srv != NULL);
    uint16_t port = server_get_port(srv);
    uint8_t pr, pg, pb;

    /* 1. Single-element array with line op */
    const char *line_json = "[{ \"op\": \"line\", \"x1\": 0, \"y1\": 15, \"x2\": 71, \"y2\": 0, \"color\": \"#00FF00\" }]";
    HttpResp r = do_request(port, "POST", "/draw", "application/json", line_json, strlen(line_json));
    assert(r.status == 200);
    assert(strstr((char *)r.body, "\"ops\":1") != NULL);
    free(r.body);

    assert(display_get_pixel(&disp, 0, 15, &pr, &pg, &pb) == MARKEE_OK);
    assert(pr == 0 && pg == 255 && pb == 0);
    assert(display_get_pixel(&disp, 71, 0, &pr, &pg, &pb) == MARKEE_OK);
    assert(pr == 0 && pg == 255 && pb == 0);

    /* 2. Multi-shape scene array: clear + rounded rect + oval + polygon */
    const char *scene_json = "["
        "{ \"op\": \"clear\" },"
        "{ \"op\": \"rect\", \"x\": 2, \"y\": 2, \"w\": 30, \"h\": 12, \"color\": \"white\", \"fill\": \"#002040\", \"radius\": 2 },"
        "{ \"op\": \"oval\", \"x\": 40, \"y\": 0, \"w\": 16, \"h\": 16, \"color\": \"yellow\", \"fill\": \"yellow\" },"
        "{ \"op\": \"polygon\", \"points\": [[60,14],[66,2],[71,14]], \"color\": \"red\", \"fill\": \"red\" }"
    "]";
    r = do_request(port, "POST", "/draw", "application/json", scene_json, strlen(scene_json));
    assert(r.status == 200);
    assert(strstr((char *)r.body, "\"ops\":4") != NULL);
    free(r.body);

    /* Rounded rect corner clipped off -> black; top edge -> white; interior -> #002040 */
    assert(display_get_pixel(&disp, 2, 2, &pr, &pg, &pb) == MARKEE_OK);
    assert(pr == 0 && pg == 0 && pb == 0);
    assert(display_get_pixel(&disp, 5, 2, &pr, &pg, &pb) == MARKEE_OK);
    assert(pr == 255 && pg == 255 && pb == 255);
    assert(display_get_pixel(&disp, 10, 7, &pr, &pg, &pb) == MARKEE_OK);
    assert(pr == 0x00 && pg == 0x20 && pb == 0x40);

    /* Oval corner outside -> black; center -> yellow */
    assert(display_get_pixel(&disp, 40, 0, &pr, &pg, &pb) == MARKEE_OK);
    assert(pr == 0 && pg == 0 && pb == 0);
    assert(display_get_pixel(&disp, 47, 7, &pr, &pg, &pb) == MARKEE_OK);
    assert(pr == 255 && pg == 255 && pb == 0);

    /* Polygon vertex & interior -> red; outside -> black */
    assert(display_get_pixel(&disp, 66, 2, &pr, &pg, &pb) == MARKEE_OK);
    assert(pr == 255 && pg == 0 && pb == 0);
    assert(display_get_pixel(&disp, 66, 10, &pr, &pg, &pb) == MARKEE_OK);
    assert(pr == 255 && pg == 0 && pb == 0);
    assert(display_get_pixel(&disp, 60, 2, &pr, &pg, &pb) == MARKEE_OK);
    assert(pr == 0 && pg == 0 && pb == 0);

    /* 3. Text op with 3-digit hex #FFF and scroll:true inside an array */
    const char *text_json = "["
        "{ \"op\": \"clear\" },"
        "{ \"op\": \"text\", \"x\": 4, \"y\": 4, \"text\": \"OK\", \"font\": \"6x8\", \"color\": \"#FFF\", \"scroll\": true }"
    "]";
    r = do_request(port, "POST", "/draw", "application/json", text_json, strlen(text_json));
    assert(r.status == 200);
    assert(strstr((char *)r.body, "\"ops\":2") != NULL);
    free(r.body);

    int lit_before = 0;
    for (int y = 4; y < 11; y++) {
        for (int x = 4; x < 16; x++) {
            assert(display_get_pixel(&disp, x, y, &pr, &pg, &pb) == MARKEE_OK);
            if (pr == 255 && pg == 255 && pb == 255) lit_before++;
        }
    }
    assert(lit_before > 10);

    display_tick(&disp, 1.0);
    display_tick(&disp, 1.5);
    int lit_after_same_box = 0;
    for (int y = 4; y < 11; y++) {
        for (int x = 4; x < 16; x++) {
            assert(display_get_pixel(&disp, x, y, &pr, &pg, &pb) == MARKEE_OK);
            if (pr == 255 && pg == 255 && pb == 255) lit_after_same_box++;
        }
    }
    assert(lit_after_same_box < lit_before);

    /* 3b. Clipped scrolling text stays strictly inside [clip_x, clip_y, clip_w, clip_h] */
    {
        const char *clip_json = "["
            "{\"op\":\"clear\"},"
            "{\"op\":\"rect\",\"x\":0,\"y\":0,\"w\":16,\"h\":16,\"fill\":\"blue\"},"
            "{\"op\":\"text\",\"x\":18,\"y\":4,\"text\":\"SCROLLING TEXT\",\"color\":\"white\","
            "\"scroll\":true,\"speed\":30,\"clip\":[18,0,54,16]}"
            "]";
        r = do_request(port, "POST", "/draw", "application/json", clip_json, strlen(clip_json));
        assert(r.status == 200);
        free(r.body);

        display_tick(&disp, 5.0);
        display_tick(&disp, 5.5); /* shifts left by 15px, well past x=18 into left region if unclipped */
        /* Left icon region x=0..15 must remain pure blue, untouched by scrolling text */
        for (int y = 0; y < 16; y++) {
            for (int x = 0; x < 16; x++) {
                assert(display_get_pixel(&disp, x, y, &pr, &pg, &pb) == MARKEE_OK);
                assert(pr == 0 && pg == 0 && pb == 255);
            }
        }
        /* Columns 16..17 gap remains black */
        for (int y = 0; y < 16; y++) {
            assert(display_get_pixel(&disp, 17, y, &pr, &pg, &pb) == MARKEE_OK);
            assert(pr == 0 && pg == 0 && pb == 0);
        }

        /* Invalid clip array rejected with 400 */
        const char *bad_clip = "[{\"op\":\"text\",\"x\":0,\"y\":0,\"text\":\"A\",\"clip\":[0,0,0,10]}]";
        r = do_request(port, "POST", "/draw", "application/json", bad_clip, strlen(bad_clip));
        assert(r.status == 400);
        free(r.body);
    }

    /* 3c. Proportional font & text alignment (center / right) */
    {
        /* Proportional font trims empty columns: "iii" = 11px (vs 18px in 6x8), "!!!" = 5px */
        int pw = draw_measure_text("iii", "prop");
        assert(pw == 11 && pw < draw_measure_text("iii", "6x8"));
        assert(draw_measure_text("!!!", "prop") == 5);

        /* Right-aligned single glyph 'I' in prop font touches right edge near x=71 */
        const char *align_json = "["
            "{\"op\":\"clear\"},"
            "{\"op\":\"text\",\"y\":4,\"text\":\"!\",\"font\":\"prop\",\"align\":\"right\",\"color\":\"red\"}"
            "]";
        r = do_request(port, "POST", "/draw", "application/json", align_json, strlen(align_json));
        assert(r.status == 200);
        free(r.body);
        /* '!' in prop is 1px wide, so right-aligned lands at x=71 */
        assert(display_get_pixel(&disp, 71, 4, &pr, &pg, &pb) == MARKEE_OK);
        assert(pr == 255 && pg == 0 && pb == 0);
        assert(display_get_pixel(&disp, 70, 4, &pr, &pg, &pb) == MARKEE_OK);
        assert(pr == 0 && pg == 0 && pb == 0);

        /* Center-aligned '!' in prop on 72px lands at x=(72-1)/2 = 35 */
        const char *ctr_json = "[{\"op\":\"clear\"},{\"op\":\"text\",\"y\":4,\"text\":\"!\",\"font\":\"prop\",\"align\":\"center\",\"color\":\"green\"}]";
        r = do_request(port, "POST", "/draw", "application/json", ctr_json, strlen(ctr_json));
        assert(r.status == 200);
        free(r.body);
        assert(display_get_pixel(&disp, 35, 4, &pr, &pg, &pb) == MARKEE_OK);
        assert(pr == 0 && pg == 255 && pb == 0);

        /* Invalid align -> 400 */
        const char *bad_align = "[{\"op\":\"text\",\"y\":4,\"text\":\"A\",\"align\":\"justify\"}]";
        r = do_request(port, "POST", "/draw", "application/json", bad_align, strlen(bad_align));
        assert(r.status == 400);
        free(r.body);
    }

    /* 3d. Large 8x11 bold font (9px caps, 2px descenders, 9px advance) */
    {
        assert(draw_measure_text("AB", "8x8") == 18);
        assert(draw_measure_text("AB", "8x11") == 18);
        assert(draw_measure_text("AB", "bold") == 18);
        assert(draw_measure_text("AB", "large") == 18);
        const char *f8_json = "[{\"op\":\"clear\"},{\"op\":\"text\",\"x\":0,\"y\":0,\"text\":\"_Ag\",\"font\":\"large\",\"color\":\"white\"}]";
        r = do_request(port, "POST", "/draw", "application/json", f8_json, strlen(f8_json));
        assert(r.status == 200);
        free(r.body);
        /* '_' in FONT8X11 is 0xFF on row 9 (y=9), 0x00 on rows 0..8 */
        for (int cx = 0; cx < 8; cx++) {
            assert(display_get_pixel(&disp, cx, 9, &pr, &pg, &pb) == MARKEE_OK);
            assert(pr == 255 && pg == 255 && pb == 255);
            assert(display_get_pixel(&disp, cx, 8, &pr, &pg, &pb) == MARKEE_OK);
            assert(pr == 0 && pg == 0 && pb == 0);
        }
        /* 'A' at x=9 has row 0 = 0x3C (bits 2..5 -> x=11..14) */
        assert(display_get_pixel(&disp, 10, 0, &pr, &pg, &pb) == MARKEE_OK);
        assert(pr == 0 && pg == 0 && pb == 0);
        assert(display_get_pixel(&disp, 11, 0, &pr, &pg, &pb) == MARKEE_OK);
        assert(pr == 255 && pg == 255 && pb == 255);
        assert(display_get_pixel(&disp, 14, 0, &pr, &pg, &pb) == MARKEE_OK);
        assert(pr == 255 && pg == 255 && pb == 255);
        assert(display_get_pixel(&disp, 15, 0, &pr, &pg, &pb) == MARKEE_OK);
        assert(pr == 0 && pg == 0 && pb == 0);
        /* 'g' at x=18 has descender hook on row 10 = 0x7E (bits 1..6 -> x=19..24) */
        assert(display_get_pixel(&disp, 19, 10, &pr, &pg, &pb) == MARKEE_OK);
        assert(pr == 255 && pg == 255 && pb == 255);
        assert(display_get_pixel(&disp, 18, 10, &pr, &pg, &pb) == MARKEE_OK);
        assert(pr == 0 && pg == 0 && pb == 0);
    }

    /* 4. Bare JSON object (not an array) and empty array [] are rejected with 400 */
    const char *bare_obj = "{ \"op\": \"line\", \"x1\": 0, \"y1\": 0, \"x2\": 5, \"y2\": 5, \"color\": \"white\" }";
    r = do_request(port, "POST", "/draw", "application/json", bare_obj, strlen(bare_obj));
    assert(r.status == 400);
    free(r.body);

    r = do_request(port, "POST", "/draw", "application/json", "[]", 2);
    assert(r.status == 400);
    free(r.body);

    /* 5. Atomic rollback: if a later op in the array fails, earlier ops are not committed */
    const char *setup = "[{\"op\":\"clear\"},{\"op\":\"pixel\",\"x\":0,\"y\":0,\"color\":\"blue\"}]";
    r = do_request(port, "POST", "/draw", "application/json", setup, strlen(setup));
    assert(r.status == 200);
    free(r.body);

    const char *bad_batch = "[{\"op\":\"pixel\",\"x\":0,\"y\":0,\"color\":\"red\"},{\"op\":\"star\"}]";
    r = do_request(port, "POST", "/draw", "application/json", bad_batch, strlen(bad_batch));
    assert(r.status == 400);
    free(r.body);

    /* Pixel (0,0) must still be blue (not overwritten by red) */
    assert(display_get_pixel(&disp, 0, 0, &pr, &pg, &pb) == MARKEE_OK);
    assert(pr == 0 && pg == 0 && pb == 255);

    server_stop(srv);
    display_destroy(&disp);
    printf("[PASS] POST /draw JSON array API (line, rect+radius, oval, polygon, text+scroll, atomic)\n");
}

static void test_monochrome_filter(void) {
    MarkeeDisplay disp;
    assert(display_init(&disp, 72, 16, false));

    /* Set distinct pure primary + white + black pixels */
    assert(display_set_pixel(&disp, 0, 0, 255, 255, 255, true) == MARKEE_OK); /* white */
    assert(display_set_pixel(&disp, 1, 0,   0, 255,   0, true) == MARKEE_OK); /* pure green */
    assert(display_set_pixel(&disp, 2, 0, 255,   0,   0, true) == MARKEE_OK); /* pure red */
    assert(display_set_pixel(&disp, 3, 0,   0,   0, 255, true) == MARKEE_OK); /* pure blue */
    assert(display_set_pixel(&disp, 4, 0,   0,   0,   0, true) == MARKEE_OK); /* black */

    MarkeeServer *srv = server_start(&disp, "127.0.0.1", 0);
    assert(srv != NULL);
    uint16_t port = server_get_port(srv);

    /* 1. Enable green monochrome filter via JSON body */
    const char *green_req = "{\"color\":\"#00ff00\"}";
    HttpResp r = do_request(port, "POST", "/monochrome", "application/json",
                            green_req, strlen(green_req));
    assert(r.status == 200);
    assert(strstr((char *)r.body, "\"hex\":\"#00ff00\"") != NULL);
    free(r.body);

    /* Check GET /info reports monochrome */
    r = do_request(port, "GET", "/info", NULL, NULL, 0);
    assert(r.status == 200);
    assert(strstr((char *)r.body, "\"monochrome\":\"#00ff00\"") != NULL);
    free(r.body);

    /* Verify BT.709 perceptual luminance ordering: white (255) > green (~220) > red (~127) > blue (~76) > black (0) */
    uint8_t wr, wg, wb, gr, gg, gb, rr, rg, rb, br, bg, bb, kr, kg, kb;
    assert(display_get_pixel(&disp, 0, 0, &wr, &wg, &wb) == MARKEE_OK);
    assert(display_get_pixel(&disp, 1, 0, &gr, &gg, &gb) == MARKEE_OK);
    assert(display_get_pixel(&disp, 2, 0, &rr, &rg, &rb) == MARKEE_OK);
    assert(display_get_pixel(&disp, 3, 0, &br, &bg, &bb) == MARKEE_OK);
    assert(display_get_pixel(&disp, 4, 0, &kr, &kg, &kb) == MARKEE_OK);

    assert(wr == 0 && wg == 255 && wb == 0);
    assert(gr == 0 && gb == 0 && rr == 0 && rb == 0 && br == 0 && bb == 0);
    assert(kr == 0 && kg == 0 && kb == 0);
    assert(wg > gg && gg > rg && rg > bg && bg > kg);

    /* 2. Switch to amber (#ffbf00) via plain text body — non-destructive from original colors */
    const char *amber_req = "#ffbf00";
    r = do_request(port, "POST", "/monochrome", "text/plain", amber_req, strlen(amber_req));
    assert(r.status == 200);
    assert(strstr((char *)r.body, "\"hex\":\"#ffbf00\"") != NULL);
    free(r.body);

    assert(display_get_pixel(&disp, 0, 0, &wr, &wg, &wb) == MARKEE_OK);
    assert(wr == 0xff && wg == 0xbf && wb == 0x00);

    /* GET /frame PNG readback reflects active amber monochrome pixels */
    r = do_request(port, "GET", "/frame", NULL, NULL, 0);
    assert(r.status == 200);
    assert(strcmp(r.content_type, "image/png") == 0);
    uint8_t *px = NULL;
    int iw = 0, ih = 0;
    assert(png_decode_rgb(r.body, r.body_len, &px, &iw, &ih));
    assert(px != NULL && iw == 72 && ih == 16);
    assert(px[0] == 0xff && px[1] == 0xbf && px[2] == 0x00); /* pixel (0,0) white -> amber */
    assert(px[3] > px[6] && px[6] > px[9]);                  /* green > red > blue */
    free(px);
    free(r.body);

    /* 3. Disable monochrome via POST {"color":null} — original full RGB colors restored */
    const char *off_req = "{\"color\":null}";
    r = do_request(port, "POST", "/monochrome", "application/json", off_req, strlen(off_req));
    assert(r.status == 200);
    assert(strstr((char *)r.body, "\"enabled\":false") != NULL);
    free(r.body);

    assert(display_get_pixel(&disp, 0, 0, &wr, &wg, &wb) == MARKEE_OK);
    assert(wr == 255 && wg == 255 && wb == 255);
    assert(display_get_pixel(&disp, 2, 0, &rr, &rg, &rb) == MARKEE_OK);
    assert(rr == 255 && rg == 0 && rb == 0);
    assert(display_get_pixel(&disp, 3, 0, &br, &bg, &bb) == MARKEE_OK);
    assert(br == 0 && bg == 0 && bb == 255);

    /* 4. Invalid monochrome color rejected with 400 */
    const char *bad = "{\"color\":\"notacolor\"}";
    r = do_request(port, "POST", "/monochrome", "application/json", bad, strlen(bad));
    assert(r.status == 400);
    free(r.body);

    server_stop(srv);
    display_destroy(&disp);
    printf("[PASS] BT.709 monochrome filter (perceptual luminance, PNG readback, non-destructive toggle)\n");
}

static void test_color_formats(void) {
    /* Shared parser: '#', '0x', bare hex, 3-digit, names; rejects junk */
    MarkeeColor c;
    assert(draw_parse_color_string("#ff5500", &c) && c.r == 0xff && c.g == 0x55 && c.b == 0x00);
    assert(draw_parse_color_string("ff5500", &c) && c.r == 0xff && c.g == 0x55 && c.b == 0x00);
    assert(draw_parse_color_string("0x11aabb", &c) && c.r == 0x11 && c.g == 0xaa && c.b == 0xbb);
    assert(draw_parse_color_string("0X11AABB", &c) && c.r == 0x11 && c.g == 0xaa && c.b == 0xbb);
    assert(draw_parse_color_string("0xf50", &c) && c.r == 0xff && c.g == 0x55 && c.b == 0x00);
    assert(draw_parse_color_string("f50", &c) && c.r == 0xff && c.g == 0x55 && c.b == 0x00);
    assert(draw_parse_color_string("amber", &c) && c.r == 255 && c.g == 191 && c.b == 0);
    assert(!draw_parse_color_string("0x", &c));
    assert(!draw_parse_color_string("0x12345", &c));
    assert(!draw_parse_color_string("#0x112233", &c));
    assert(!draw_parse_color_string("notacolor", &c));

    MarkeeDisplay disp;
    assert(display_init(&disp, 72, 16, false));
    MarkeeServer *srv = server_start(&disp, "127.0.0.1", 0);
    assert(srv != NULL);
    uint16_t port = server_get_port(srv);

    struct {
        const char *method;
        const char *path;
        const char *body;
        uint8_t r, g, b;
    } ok_cases[] = {
        {"POST", "/fill?color=0x11aabb", NULL, 0x11, 0xaa, 0xbb},
        {"POST", "/fill?color=%2322ccdd", NULL, 0x22, 0xcc, 0xdd},
        {"POST", "/fill?color=f50", NULL, 0xff, 0x55, 0x00},
        {"POST", "/fill?color=amber", NULL, 255, 191, 0},
        {"POST", "/fill", "{\"color\":\"teal\"}", 0, 128, 128},
        {"POST", "/fill", "{\"color\":\"0x010203\"}", 1, 2, 3},
        {"POST", "/pixel?x=3&y=4&color=0xabcdef", NULL, 0xab, 0xcd, 0xef},
        {"POST", "/pixel?x=3&y=4&color=red", NULL, 255, 0, 0},
    };
    for (size_t i = 0; i < sizeof(ok_cases) / sizeof(ok_cases[0]); i++) {
        const char *body = ok_cases[i].body;
        HttpResp r = do_request(port, ok_cases[i].method, ok_cases[i].path,
                                body ? "application/json" : NULL,
                                (const uint8_t *)body, body ? strlen(body) : 0);
        assert(r.status == 200);
        free(r.body);
        uint8_t pr = 0, pg = 0, pb = 0;
        assert(display_get_pixel(&disp, 3, 4, &pr, &pg, &pb) == MARKEE_OK);
        assert(pr == ok_cases[i].r && pg == ok_cases[i].g && pb == ok_cases[i].b);
    }

    /* Invalid colors are rejected */
    HttpResp r = do_request(port, "POST", "/fill?color=0xzzzzzz", NULL, NULL, 0);
    assert(r.status == 400);
    free(r.body);

    /* /monochrome and /draw accept 0x too */
    r = do_request(port, "POST", "/monochrome?color=0x00ff00", NULL, NULL, 0);
    assert(r.status == 200);
    assert(strstr((char *)r.body, "\"hex\":\"#00ff00\"") != NULL);
    free(r.body);
    r = do_request(port, "DELETE", "/monochrome", NULL, NULL, 0);
    free(r.body);

    const char *draw = "[{\"op\":\"pixel\",\"x\":3,\"y\":4,\"color\":\"0x0a0b0c\"}]";
    r = do_request(port, "POST", "/draw", "application/json", (const uint8_t *)draw, strlen(draw));
    assert(r.status == 200);
    free(r.body);
    uint8_t pr = 0, pg = 0, pb = 0;
    assert(display_get_pixel(&disp, 3, 4, &pr, &pg, &pb) == MARKEE_OK);
    assert(pr == 0x0a && pg == 0x0b && pb == 0x0c);

    server_stop(srv);
    display_destroy(&disp);
    printf("[PASS] unified color parsing (#hex, 0xhex, bare hex, 3-digit, names) across endpoints\n");
}


/* Send a raw request on a fresh connection and read until the server closes. */
static char *raw_exchange(uint16_t port, const char *req, size_t req_len) {
    int fd = connect_local(port);
    send_all(fd, req, req_len);
    size_t cap = 4096, got = 0;
    char *buf = malloc(cap);
    assert(buf != NULL);
    for (;;) {
        if (got + 1 >= cap) {
            cap *= 2;
            buf = realloc(buf, cap);
            assert(buf != NULL);
        }
        ssize_t n = recv(fd, buf + got, cap - got - 1, 0);
        if (n <= 0) break;
        got += (size_t)n;
    }
    buf[got] = '\0';
    close(fd);
    return buf;
}

static void test_audit_fixes(void) {
    MarkeeDisplay disp;
    assert(display_init(&disp, 72, 16, false));
    MarkeeServer *srv = server_start(&disp, "127.0.0.1", 0);
    assert(srv != NULL);
    uint16_t port = server_get_port(srv);
    uint8_t pr, pg, pb;

    /* Draw error messages that echo user input are valid, escaped JSON */
    {
        const char *body = "[{\"op\":\"bad\\\"op\"}]";
        HttpResp r = do_request(port, "POST", "/draw", "application/json",
                                (const uint8_t *)body, strlen(body));
        assert(r.status == 400);
        char perr[128];
        JsonValue *j = json_parse((const char *)r.body, r.body_len, perr, sizeof(perr));
        assert(j != NULL && j->type == JSON_OBJECT);
        const char *msg = json_as_string(json_obj_get(j, "error"));
        assert(msg && strstr(msg, "bad\"op"));
        json_free(j);
        free(r.body);
    }

    /* Wrong method on a known path -> 405 with Allow; unknown path still 404 */
    {
        const char *req = "GET /fill HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
        char *resp = raw_exchange(port, req, strlen(req));
        assert(strncmp(resp, "HTTP/1.1 405", 12) == 0);
        assert(strstr(resp, "\r\nAllow: POST, OPTIONS\r\n"));
        free(resp);
        HttpResp r = do_request(port, "GET", "/nope", NULL, NULL, 0);
        assert(r.status == 404);
        free(r.body);
    }

    /* Query values are URL-decoded (%XX and '+') */
    {
        HttpResp r = do_request(port, "POST", "/fill?color=%30x%31%32%33%34%35%36", NULL, NULL, 0);
        assert(r.status == 200);
        free(r.body);
        assert(display_get_pixel(&disp, 0, 0, &pr, &pg, &pb) == MARKEE_OK);
        assert(pr == 0x12 && pg == 0x34 && pb == 0x56);
    }

    /* Real JSON parsing: key names inside string values don't confuse lookup */
    {
        const char *body = "{\"note\":\"\\\"color\\\":\\\"red\\\"\",\"r\":1,\"g\":2,\"b\":3}";
        HttpResp r = do_request(port, "POST", "/fill", "application/json",
                                (const uint8_t *)body, strlen(body));
        assert(r.status == 200);
        free(r.body);
        assert(display_get_pixel(&disp, 0, 0, &pr, &pg, &pb) == MARKEE_OK);
        assert(pr == 1 && pg == 2 && pb == 3);
    }

    /* Brightness body must be a whole number or JSON; trailing junk is rejected */
    {
        HttpResp r = do_request(port, "POST", "/brightness", "text/plain",
                                (const uint8_t *)"75abc", 5);
        assert(r.status == 400);
        free(r.body);
        r = do_request(port, "POST", "/brightness", "text/plain", (const uint8_t *)" 60\n", 4);
        assert(r.status == 200);
        free(r.body);
        r = do_request(port, "POST", "/brightness", "application/json",
                       (const uint8_t *)"{\"brightness\":70}", strlen("{\"brightness\":70}"));
        assert(r.status == 200);
        free(r.body);
    }

    /* Over-long request target -> 414 instead of silent truncation */
    {
        char req[900];
        int n = snprintf(req, sizeof(req), "GET /info?x=");
        memset(req + n, 'a', 600);
        n += 600;
        n += snprintf(req + n, sizeof(req) - (size_t)n, " HTTP/1.1\r\nHost: x\r\n\r\n");
        char *resp = raw_exchange(port, req, (size_t)n);
        assert(strncmp(resp, "HTTP/1.1 414", 12) == 0);
        free(resp);

        char big[1400];
        memcpy(big, "GET /", 5);
        memset(big + 5, 'a', 1200);
        n = 1205 + snprintf(big + 1205, sizeof(big) - 1205, " HTTP/1.1\r\nHost: x\r\n\r\n");
        resp = raw_exchange(port, big, (size_t)n);
        assert(strncmp(resp, "HTTP/1.1 414", 12) == 0);
        free(resp);
    }

    /* Shapes with no color keys default to a white outline; pixel defaults to white */
    {
        HttpResp r = do_request(port, "POST", "/clear", NULL, NULL, 0);
        free(r.body);
        const char *body = "[{\"op\":\"rect\",\"x\":0,\"y\":0,\"w\":4,\"h\":4},"
                           "{\"op\":\"pixel\",\"x\":10,\"y\":10},"
                           "{\"op\":\"pixel\",\"x\":11,\"y\":10,\"color\":\"none\"}]";
        r = do_request(port, "POST", "/draw", "application/json",
                       (const uint8_t *)body, strlen(body));
        assert(r.status == 200);
        free(r.body);
        assert(display_get_pixel(&disp, 0, 0, &pr, &pg, &pb) == MARKEE_OK);
        assert(pr == 255 && pg == 255 && pb == 255);
        assert(display_get_pixel(&disp, 1, 1, &pr, &pg, &pb) == MARKEE_OK);
        assert(pr == 0 && pg == 0 && pb == 0);
        assert(display_get_pixel(&disp, 10, 10, &pr, &pg, &pb) == MARKEE_OK);
        assert(pr == 255 && pg == 255 && pb == 255);
        assert(display_get_pixel(&disp, 11, 10, &pr, &pg, &pb) == MARKEE_OK);
        assert(pr == 0 && pg == 0 && pb == 0);
    }

    server_stop(srv);

    /* Binding by hostname and IPv6 literal */
    const char *hosts[] = {"localhost", "::1"};
    for (size_t i = 0; i < 2; i++) {
        MarkeeServer *s2 = server_start(&disp, hosts[i], 0);
        if (!s2 && i == 1) {
            printf("  (IPv6 loopback unavailable; skipped ::1 bind)\n");
            continue;
        }
        assert(s2 != NULL);
        assert(server_get_port(s2) != 0);
        server_stop(s2);
    }

    display_destroy(&disp);
    printf("[PASS] audit fixes (escaping, 405, URL decode, JSON, strict brightness, 414, defaults, bind)\n");
}

static void test_alert_audio_synthesis(void) {
    /* Identifier parsing: 1..3 and case-insensitive names; invalid values rejected */
    assert(audio_parse_alert_id("1") == 1);
    assert(audio_parse_alert_id("2") == 2);
    assert(audio_parse_alert_id("3") == 3);
    assert(audio_parse_alert_id("ding") == 1);
    assert(audio_parse_alert_id("CHIME") == 2);
    assert(audio_parse_alert_id(" Bell ") == 3);
    assert(audio_parse_alert_id("0") == 0);
    assert(audio_parse_alert_id("4") == 0);
    assert(audio_parse_alert_id("siren") == 0);
    assert(audio_parse_alert_id("") == 0);
    assert(audio_parse_alert_id(NULL) == 0);

    /* macOS system alert sound name parsing */
    assert(strcmp(audio_parse_system_sound("glass"), "Glass") == 0);
    assert(strcmp(audio_parse_system_sound("PING"), "Ping") == 0);
    assert(strcmp(audio_parse_system_sound(" tink "), "Tink") == 0);
    assert(audio_parse_system_sound("siren") == NULL);
    assert(audio_parse_system_sound("") == NULL);
    assert(audio_parse_system_sound(NULL) == NULL);

    int16_t *pcms[MARKEE_ALERT_COUNT] = {0};
    size_t counts[MARKEE_ALERT_COUNT] = {0};

    for (int id = 1; id <= MARKEE_ALERT_COUNT; id++) {
        const MarkeeAlertInfo *info = audio_get_alert_info(id);
        assert(info != NULL && info->id == id && info->name != NULL && info->duration_ms > 0);

        unsigned int sr = 0;
        assert(audio_synthesize_pcm(id, &pcms[id - 1], &counts[id - 1], &sr));
        assert(sr == 44100U);
        assert(counts[id - 1] >= sr / 4); /* at least 250 ms */

        int16_t *s = pcms[id - 1];
        size_t n = counts[id - 1];

        /* Starts and ends cleanly near zero (no DC step / click) */
        assert(abs(s[0]) < 16);
        assert(abs(s[n - 1]) < 16);

        /* Compute peak, RMS, and DC mean */
        int peak = 0;
        double sum = 0.0;
        double sum_sq = 0.0;
        for (size_t i = 0; i < n; i++) {
            int a = abs(s[i]);
            if (a > peak) peak = a;
            double v = (double)s[i] / 32767.0;
            sum += v;
            sum_sq += v * v;
        }
        double rms = sqrt(sum_sq / (double)n);
        double dc = fabs(sum / (double)n);

        /* Comfortable non-clipping peak (~0.50 full scale) and audible energy */
        assert(peak >= 12000 && peak <= 20000);
        assert(rms > 0.03 && rms < 0.45);
        assert(dc < 0.01);
    }

    /* Verify all 3 sounds are distinct waveforms */
    assert(counts[0] != counts[1] && counts[1] != counts[2]);
    assert(memcmp(pcms[0], pcms[1], counts[0] < counts[1] ? counts[0] : counts[1]) != 0);
    assert(memcmp(pcms[1], pcms[2], counts[1] < counts[2] ? counts[1] : counts[2]) != 0);

    for (int i = 0; i < MARKEE_ALERT_COUNT; i++) free(pcms[i]);

    /* Custom melody synthesis (notes + rests + sharp/flat + invalid rejection) */
    int16_t *mpcm = NULL;
    size_t mframes = 0;
    unsigned int msr = 0;
    assert(audio_synthesize_melody_pcm("C5:120,E5:120,R:60,G#5:200,Bb4:150", &mpcm, &mframes, &msr));
    assert(mpcm != NULL && msr == 44100U && mframes > 30000);
    free(mpcm);
    assert(!audio_synthesize_melody_pcm("Z9:100", &mpcm, &mframes, &msr));
    assert(!audio_synthesize_melody_pcm("", &mpcm, &mframes, &msr));

    printf("[PASS] synthesized alert sounds & custom melodies (ding, chime, bell, note sequences)\n");
}

static void test_alert_http_api(void) {
    MarkeeDisplay disp;
    assert(display_init(&disp, 72, 16, true));
    /* Silent engine (open_device=false) so unit tests don't play audio out loud */
    MarkeeAudio *audio = audio_create(false);
    assert(audio != NULL);
    assert(!audio_is_ready(audio));

    MarkeeServer *srv = server_start_ex(&disp, audio, "127.0.0.1", 0, NULL);
    assert(srv != NULL);
    uint16_t port = server_get_port(srv);

    /* 1. GET /alert lists all 3 sounds and audio state */
    HttpResp r = do_request(port, "GET", "/alert", NULL, NULL, 0);
    assert(r.status == 200);
    JsonValue *j = json_parse((const char *)r.body, r.body_len, NULL, 0);
    assert(j != NULL && j->type == JSON_OBJECT);
    const JsonValue *sounds = json_obj_get(j, "sounds");
    assert(sounds != NULL && sounds->type == JSON_ARRAY && sounds->u.arr.count == 3);
    assert(strstr((char *)r.body, "\"name\":\"ding\"") != NULL);
    assert(strstr((char *)r.body, "\"name\":\"chime\"") != NULL);
    assert(strstr((char *)r.body, "\"name\":\"bell\"") != NULL);
    json_free(j);
    free(r.body);

    /* GET /alerts alias works too */
    r = do_request(port, "GET", "/alerts", NULL, NULL, 0);
    assert(r.status == 200);
    free(r.body);

    /* GET /info includes audio_ready, alert_sounds, and font metrics */
    r = do_request(port, "GET", "/info", NULL, NULL, 0);
    assert(r.status == 200);
    assert(strstr((char *)r.body, "\"audio_ready\":false") != NULL);
    assert(strstr((char *)r.body, "\"alert_sounds\":3") != NULL);
    assert(strstr((char *)r.body, "\"fonts\":{") != NULL);
    assert(strstr((char *)r.body, "\"small\":{\"height\":5,\"cap_height\":5,\"descender\":0,\"advance\":4") != NULL);
    assert(strstr((char *)r.body, "\"medium\":{\"height\":9,\"cap_height\":7,\"descender\":2,\"advance\":6") != NULL);
    assert(strstr((char *)r.body, "\"prop\":{\"height\":9,\"cap_height\":7,\"descender\":2,\"advance\":null") != NULL);
    assert(strstr((char *)r.body, "\"large\":{\"height\":11,\"cap_height\":9,\"descender\":2,\"advance\":9") != NULL);
    free(r.body);

    /* 2. POST /alert with empty body defaults to sound 1 (ding) at volume 100 */
    r = do_request(port, "POST", "/alert", NULL, NULL, 0);
    assert(r.status == 200);
    assert(strstr((char *)r.body, "\"id\":1") != NULL);
    assert(strstr((char *)r.body, "\"name\":\"ding\"") != NULL);
    assert(strstr((char *)r.body, "\"volume\":100") != NULL);
    assert(strstr((char *)r.body, "\"played\":false") != NULL);
    assert(audio_get_trigger_count(audio) == 1);
    assert(audio_get_last_alert_id(audio) == 1);
    assert(audio_get_last_volume(audio) == 100);
    free(r.body);

    /* 3. POST /alert/<id|name> with path segments and optional volume */
    r = do_request(port, "POST", "/alert/2?volume=75", NULL, NULL, 0);
    assert(r.status == 200);
    assert(strstr((char *)r.body, "\"id\":2") != NULL);
    assert(strstr((char *)r.body, "\"name\":\"chime\"") != NULL);
    assert(strstr((char *)r.body, "\"volume\":75") != NULL);
    assert(audio_get_last_alert_id(audio) == 2);
    assert(audio_get_last_volume(audio) == 75);
    free(r.body);

    const char *vol_body = "{\"volume\":40}";
    r = do_request(port, "POST", "/alert/bell", "application/json", vol_body, strlen(vol_body));
    assert(r.status == 200);
    assert(strstr((char *)r.body, "\"id\":3") != NULL);
    assert(strstr((char *)r.body, "\"name\":\"bell\"") != NULL);
    assert(strstr((char *)r.body, "\"volume\":40") != NULL);
    assert(audio_get_last_alert_id(audio) == 3);
    assert(audio_get_last_volume(audio) == 40);
    free(r.body);

    /* 4. POST /alert via query, JSON body, and plain text body */
    r = do_request(port, "POST", "/alert?sound=chime&volume=60", NULL, NULL, 0);
    assert(r.status == 200);
    assert(audio_get_last_alert_id(audio) == 2 && audio_get_last_volume(audio) == 60);
    free(r.body);

    const char *json_req = "{\"sound\":\"bell\",\"volume\":85}";
    r = do_request(port, "POST", "/alert", "application/json", json_req, strlen(json_req));
    assert(r.status == 200);
    assert(audio_get_last_alert_id(audio) == 3 && audio_get_last_volume(audio) == 85);
    free(r.body);

    const char *json_num = "{\"id\":1}";
    r = do_request(port, "POST", "/alert", "application/json", json_num, strlen(json_num));
    assert(r.status == 200);
    assert(audio_get_last_alert_id(audio) == 1 && audio_get_last_volume(audio) == 100);
    free(r.body);

    const char *plain = "chime\n";
    r = do_request(port, "POST", "/alert", "text/plain", plain, strlen(plain));
    assert(r.status == 200);
    assert(audio_get_last_alert_id(audio) == 2);
    free(r.body);

    /* Alerts must NOT stop the demo or increment frames_received */
    assert(display_is_demo_active(&disp));
    assert(display_get_frames_received(&disp) == 0);
    assert(audio_get_trigger_count(audio) == 7);

    /* 5. Error handling: 404 unknown path sound, 400 invalid query/body/volume, 405 wrong method */
    r = do_request(port, "POST", "/alert/99", NULL, NULL, 0);
    assert(r.status == 404);
    free(r.body);

    r = do_request(port, "POST", "/alert/siren", NULL, NULL, 0);
    assert(r.status == 404);
    free(r.body);

    r = do_request(port, "POST", "/alert?sound=99", NULL, NULL, 0);
    assert(r.status == 400);
    free(r.body);

    r = do_request(port, "POST", "/alert?volume=150", NULL, NULL, 0);
    assert(r.status == 400);
    free(r.body);

    r = do_request(port, "POST", "/alert/1?volume=-1", NULL, NULL, 0);
    assert(r.status == 400);
    free(r.body);

    r = do_request(port, "POST", "/alert", "text/plain", "nope", 4);
    assert(r.status == 400);
    free(r.body);

    const char *get_alert1 = "GET /alert/1 HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
    char *raw = raw_exchange(port, get_alert1, strlen(get_alert1));
    assert(strncmp(raw, "HTTP/1.1 405", 12) == 0);
    assert(strstr(raw, "\r\nAllow: POST, OPTIONS\r\n") != NULL);
    free(raw);

    const char *del_alert = "DELETE /alert HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
    raw = raw_exchange(port, del_alert, strlen(del_alert));
    assert(strncmp(raw, "HTTP/1.1 405", 12) == 0);
    assert(strstr(raw, "\r\nAllow: GET, POST, OPTIONS\r\n") != NULL);
    free(raw);

    /* Failed requests did not increment trigger_count */
    assert(audio_get_trigger_count(audio) == 7);

    /* 6. Custom melody via POST /alert */
    const char *mel_req = "{\"melody\":\"C5:100,E5:100,G5:200\",\"volume\":75}";
    r = do_request(port, "POST", "/alert", "application/json", mel_req, strlen(mel_req));
    assert(r.status == 200);
    assert(strstr((char *)r.body, "\"melody\":\"C5:100,E5:100,G5:200\"") != NULL);
    free(r.body);
    assert(audio_get_trigger_count(audio) == 8);

    const char *bad_mel = "{\"melody\":\"X5:100\"}";
    r = do_request(port, "POST", "/alert", "application/json", bad_mel, strlen(bad_mel));
    assert(r.status == 400);
    free(r.body);

    /* 7. Native macOS system sound names via path and query */
    r = do_request(port, "POST", "/alert/glass", NULL, NULL, 0);
    assert(r.status == 200);
    assert(strstr((char *)r.body, "\"system_sound\":\"Glass\"") != NULL);
    free(r.body);

    r = do_request(port, "POST", "/alert?sound=ping&volume=55", NULL, NULL, 0);
    assert(r.status == 200);
    assert(strstr((char *)r.body, "\"system_sound\":\"Ping\"") != NULL);
    assert(strstr((char *)r.body, "\"volume\":55") != NULL);
    free(r.body);

    assert(audio_get_trigger_count(audio) == 10);
    audio_set_temp_muted(audio, true);
    audio_set_temp_muted(audio, false);

    server_stop(srv);
    audio_destroy(audio);
    display_destroy(&disp);
    printf("[PASS] /alert HTTP API (GET list, POST /alert/<id|name>, query/JSON/text, volume, 400/404/405)\n");
}

/* --- Minimal GIF89a test builder (emits valid LZW streams with Clear codes) --- */

typedef struct {
    uint8_t *buf;
    size_t len;
    size_t cap;
} ByteBuf;

static void bb_push(ByteBuf *b, uint8_t v) {
    if (b->len == b->cap) {
        size_t ncap = b->cap ? b->cap * 2 : 256;
        b->buf = realloc(b->buf, ncap);
        assert(b->buf != NULL);
        b->cap = ncap;
    }
    b->buf[b->len++] = v;
}

static void bb_push_bytes(ByteBuf *b, const void *src, size_t n) {
    const uint8_t *p = (const uint8_t *)src;
    for (size_t i = 0; i < n; i++) bb_push(b, p[i]);
}

static void bb_push_u16(ByteBuf *b, uint16_t v) {
    bb_push(b, (uint8_t)(v & 0xFF));
    bb_push(b, (uint8_t)((v >> 8) & 0xFF));
}

typedef struct {
    ByteBuf *out;
    uint8_t sub[255];
    size_t sub_len;
    uint32_t bit_buf;
    int bit_count;
} GifBitWriter;

static void bw_flush_sub(GifBitWriter *w) {
    if (w->sub_len > 0) {
        bb_push(w->out, (uint8_t)w->sub_len);
        bb_push_bytes(w->out, w->sub, w->sub_len);
        w->sub_len = 0;
    }
}

static void bw_write_code(GifBitWriter *w, int code, int bits) {
    w->bit_buf |= ((uint32_t)code << w->bit_count);
    w->bit_count += bits;
    while (w->bit_count >= 8) {
        w->sub[w->sub_len++] = (uint8_t)(w->bit_buf & 0xFF);
        w->bit_buf >>= 8;
        w->bit_count -= 8;
        if (w->sub_len == 255) bw_flush_sub(w);
    }
}

static void bw_finish(GifBitWriter *w) {
    if (w->bit_count > 0) {
        w->sub[w->sub_len++] = (uint8_t)(w->bit_buf & 0xFF);
        w->bit_buf = 0;
        w->bit_count = 0;
    }
    bw_flush_sub(w);
    bb_push(w->out, 0x00); /* sub-block terminator */
}

static void gif_begin(ByteBuf *b, uint16_t w, uint16_t h,
                      const uint8_t *gct, int gct_exp /* 0..7 => 2^(exp+1) colors; <0 = no GCT */) {
    bb_push_bytes(b, "GIF89a", 6);
    bb_push_u16(b, w);
    bb_push_u16(b, h);
    uint8_t packed = (gct_exp >= 0) ? (uint8_t)(0x80U | (gct_exp & 0x07)) : 0x00;
    bb_push(b, packed);
    bb_push(b, 0x00); /* bg index */
    bb_push(b, 0x00); /* aspect */
    if (gct_exp >= 0 && gct) {
        size_t n = (size_t)1U << (gct_exp + 1);
        bb_push_bytes(b, gct, n * 3);
    }
}

static void gif_add_netscape(ByteBuf *b, uint16_t iters) {
    bb_push(b, 0x21);
    bb_push(b, 0xFF);
    bb_push(b, 11);
    bb_push_bytes(b, "NETSCAPE2.0", 11);
    bb_push(b, 3);
    bb_push(b, 0x01);
    bb_push_u16(b, iters);
    bb_push(b, 0x00);
}

static void gif_add_frame(ByteBuf *b, uint16_t fx, uint16_t fy, uint16_t fw, uint16_t fh,
                          uint16_t delay_cs, uint8_t disposal,
                          bool has_trans, uint8_t trans_idx,
                          bool interlaced,
                          const uint8_t *lct, int lct_exp,
                          const uint8_t *indices) {
    /* Graphic Control Extension */
    bb_push(b, 0x21);
    bb_push(b, 0xF9);
    bb_push(b, 4);
    uint8_t gce_packed = (uint8_t)(((disposal & 0x07U) << 2) | (has_trans ? 1U : 0U));
    bb_push(b, gce_packed);
    bb_push_u16(b, delay_cs);
    bb_push(b, trans_idx);
    bb_push(b, 0x00);

    /* Image Descriptor */
    bb_push(b, 0x2C);
    bb_push_u16(b, fx);
    bb_push_u16(b, fy);
    bb_push_u16(b, fw);
    bb_push_u16(b, fh);
    uint8_t img_packed = (interlaced ? 0x40U : 0x00U) |
                         ((lct_exp >= 0) ? (uint8_t)(0x80U | (lct_exp & 0x07)) : 0x00U);
    bb_push(b, img_packed);
    if (lct_exp >= 0 && lct) {
        size_t n = (size_t)1U << (lct_exp + 1);
        bb_push_bytes(b, lct, n * 3);
    }

    /* Uncompressed-style valid LZW stream (min_code_size = 8, clear every 200 pixels so code
     * size stays 9 bits while exercising real LZW table additions + clear resets). */
    const uint8_t min_cs = 8;
    const int clear_code = 256;
    const int eoi_code = 257;
    bb_push(b, min_cs);

    GifBitWriter bw;
    memset(&bw, 0, sizeof(bw));
    bw.out = b;
    bw_write_code(&bw, clear_code, 9);
    int emitted_since_clear = 0;
    size_t count = (size_t)fw * (size_t)fh;
    for (size_t i = 0; i < count; i++) {
        bw_write_code(&bw, indices[i], 9);
        emitted_since_clear++;
        if (emitted_since_clear >= 200) {
            bw_write_code(&bw, clear_code, 9);
            emitted_since_clear = 0;
        }
    }
    bw_write_code(&bw, eoi_code, 9);
    bw_finish(&bw);
}

static void gif_end(ByteBuf *b) {
    bb_push(b, 0x3B);
}

static void test_gif_decoder_crop_center_and_features(void) {
    /* 1. Too small (10x6) on 72x16 -> centered at x=31..40, y=5..10, black margins */
    {
        uint8_t gct[4 * 3] = {
            0, 0, 0,       /* 0: black */
            255, 0, 0,     /* 1: red */
            0, 255, 0,     /* 2: green */
            0, 0, 255      /* 3: blue */
        };
        uint8_t px[10 * 6];
        memset(px, 1, sizeof(px));
        px[0] = 2;              /* top-left of GIF = green */
        px[5 * 10 + 9] = 3;     /* bottom-right of GIF = blue */

        ByteBuf bb = {0};
        gif_begin(&bb, 10, 6, gct, 1);
        gif_add_frame(&bb, 0, 0, 10, 6, 5, 0, false, 0, false, NULL, -1, px);
        gif_end(&bb);

        MarkeeGif *gif = NULL;
        char err[128] = {0};
        assert(gif_decode(bb.buf, bb.len, 72, 16, &gif, err, sizeof(err)));
        assert(gif != NULL);
        assert(gif->src_width == 10 && gif->src_height == 6);
        assert(gif->width == 72 && gif->height == 16);
        assert(gif->frame_count == 1);
        assert(gif->delays_ms[0] == 50);

        /* Outside centered box -> black */
        const uint8_t *f0 = gif->frames;
        assert(f0[(0 * 72 + 0) * 3 + 0] == 0 && f0[(0 * 72 + 0) * 3 + 1] == 0);
        assert(f0[(5 * 72 + 30) * 3 + 0] == 0 && f0[(5 * 72 + 30) * 3 + 1] == 0);
        assert(f0[(4 * 72 + 31) * 3 + 0] == 0 && f0[(4 * 72 + 31) * 3 + 1] == 0);

        /* Top-left of GIF at (31, 5) -> green */
        assert(f0[(5 * 72 + 31) * 3 + 0] == 0 &&
               f0[(5 * 72 + 31) * 3 + 1] == 255 &&
               f0[(5 * 72 + 31) * 3 + 2] == 0);
        /* Interior at (35, 7) -> red */
        assert(f0[(7 * 72 + 35) * 3 + 0] == 255 &&
               f0[(7 * 72 + 35) * 3 + 1] == 0 &&
               f0[(7 * 72 + 35) * 3 + 2] == 0);
        /* Bottom-right of GIF at (40, 10) -> blue */
        assert(f0[(10 * 72 + 40) * 3 + 0] == 0 &&
               f0[(10 * 72 + 40) * 3 + 1] == 0 &&
               f0[(10 * 72 + 40) * 3 + 2] == 255);
        /* Just past bottom-right at (41, 10) -> black */
        assert(f0[(10 * 72 + 41) * 3 + 2] == 0);

        gif_free(gif);
        free(bb.buf);
    }

    /* 2. Too big (100x24) on 72x16 -> center-cropped (src_x0=14, src_y0=4) */
    {
        uint8_t gct[256 * 3];
        memset(gct, 0, sizeof(gct));
        for (int i = 0; i < 256; i++) {
            gct[i * 3 + 0] = (uint8_t)i;
            gct[i * 3 + 1] = (uint8_t)(255 - i);
            gct[i * 3 + 2] = (uint8_t)((i * 3) & 0xFF);
        }
        uint8_t px[100 * 24];
        for (int y = 0; y < 24; y++) {
            for (int x = 0; x < 100; x++) {
                px[y * 100 + x] = (uint8_t)((x + y * 5) & 0xFF);
            }
        }
        ByteBuf bb = {0};
        gif_begin(&bb, 100, 24, gct, 7);
        gif_add_frame(&bb, 0, 0, 100, 24, 4, 0, false, 0, false, NULL, -1, px);
        gif_end(&bb);

        MarkeeGif *gif = NULL;
        assert(gif_decode(bb.buf, bb.len, 72, 16, &gif, NULL, 0));
        assert(gif->src_width == 100 && gif->src_height == 24);
        /* Display (0,0) == source (14,4) */
        uint8_t idx00 = px[4 * 100 + 14];
        assert(gif->frames[0] == gct[idx00 * 3 + 0] &&
               gif->frames[1] == gct[idx00 * 3 + 1] &&
               gif->frames[2] == gct[idx00 * 3 + 2]);
        /* Display (71,15) == source (85,19) */
        uint8_t idx11 = px[19 * 100 + 85];
        size_t off11 = (15 * 72 + 71) * 3;
        assert(gif->frames[off11 + 0] == gct[idx11 * 3 + 0] &&
               gif->frames[off11 + 1] == gct[idx11 * 3 + 1] &&
               gif->frames[off11 + 2] == gct[idx11 * 3 + 2]);

        gif_free(gif);
        free(bb.buf);
    }

    /* 3. Mixed axis (100x8 on 72x16): center-cropped X (src_x0=14), centered Y (dst_y0=4) */
    {
        uint8_t gct[4 * 3] = {0, 0, 0,  255, 191, 0,  0, 200, 255,  255, 255, 255};
        uint8_t px[100 * 8];
        memset(px, 1, sizeof(px));
        px[0 * 100 + 14] = 2; /* visible top-left after X crop */

        ByteBuf bb = {0};
        gif_begin(&bb, 100, 8, gct, 1);
        gif_add_frame(&bb, 0, 0, 100, 8, 10, 0, false, 0, false, NULL, -1, px);
        gif_end(&bb);

        MarkeeGif *gif = NULL;
        assert(gif_decode(bb.buf, bb.len, 72, 16, &gif, NULL, 0));
        /* Rows 0..3 and 12..15 are black */
        assert(gif->frames[(3 * 72 + 0) * 3 + 0] == 0);
        assert(gif->frames[(12 * 72 + 0) * 3 + 0] == 0);
        /* (0, 4) matches source (14, 0) -> cyan (0, 200, 255) */
        assert(gif->frames[(4 * 72 + 0) * 3 + 0] == 0 &&
               gif->frames[(4 * 72 + 0) * 3 + 1] == 200 &&
               gif->frames[(4 * 72 + 0) * 3 + 2] == 255);
        /* (1, 4) -> amber (255, 191, 0) */
        assert(gif->frames[(4 * 72 + 1) * 3 + 0] == 255 &&
               gif->frames[(4 * 72 + 1) * 3 + 1] == 191 &&
               gif->frames[(4 * 72 + 1) * 3 + 2] == 0);

        gif_free(gif);
        free(bb.buf);
    }

    /* 4. Per-frame Local Color Table, transparency, disposal 1/2/3, interlacing, delay clamping */
    {
        uint8_t gct[4 * 3] = {
            0, 0, 0,        /* 0: black */
            200, 0, 0,      /* 1: red */
            0, 200, 0,      /* 2: green */
            0, 0, 200       /* 3: blue */
        };
        uint8_t lct[4 * 3] = {
            0, 0, 0,        /* 0: transparent */
            255, 255, 0,    /* 1: yellow (different from GCT!) */
            255, 0, 255,    /* 2: magenta */
            0, 255, 255     /* 3: cyan */
        };

        /* 8x8 GIF on 8x8 display, 4 frames:
         * Frame 0: full 8x8 red (interlaced!), disposal=1 (leave), delay=4 cs (40 ms)
         * Frame 1: 4x4 sub-rect at (2,2) with LCT yellow & index 0 transparent, disposal=3 (restore prev), delay=0 cs -> clamped 100 ms
         * Frame 2: 2x2 sub-rect at (0,0) green (GCT), disposal=2 (restore bg), delay=6 cs (60 ms)
         * Frame 3: 1x1 sub-rect at (7,7) blue (GCT), disposal=0, delay=1 cs -> clamped 100 ms */
        uint8_t f0_px[64];
        memset(f0_px, 1, sizeof(f0_px));
        /* Interlaced pass 0 starts at row 0, pass 3 has row 1 -> put index 3 at pass-0 row 0, col 0 */
        f0_px[0] = 3; /* row 0, col 0 => blue */

        uint8_t f1_px[16];
        memset(f1_px, 1, sizeof(f1_px)); /* yellow in LCT */
        f1_px[0] = 0;                    /* transparent at (2,2) => red shows through! */

        uint8_t f2_px[4] = {2, 2, 2, 2}; /* green at (0..1, 0..1) */
        uint8_t f3_px[1] = {3};          /* blue at (7,7) */

        ByteBuf bb = {0};
        gif_begin(&bb, 8, 8, gct, 1);
        gif_add_netscape(&bb, 0); /* infinite loop */
        gif_add_frame(&bb, 0, 0, 8, 8, 4, 1, false, 0, true, NULL, -1, f0_px);
        gif_add_frame(&bb, 2, 2, 4, 4, 0, 3, true, 0, false, lct, 1, f1_px);
        gif_add_frame(&bb, 0, 0, 2, 2, 6, 2, false, 0, false, NULL, -1, f2_px);
        gif_add_frame(&bb, 7, 7, 1, 1, 1, 0, false, 0, false, NULL, -1, f3_px);
        gif_end(&bb);

        MarkeeGif *gif = NULL;
        assert(gif_decode(bb.buf, bb.len, 8, 8, &gif, NULL, 0));
        assert(gif->frame_count == 4);
        assert(gif->loop_count == 0);
        assert(gif->delays_ms[0] == 40);
        assert(gif->delays_ms[1] == 100); /* 0 cs clamped to 100 ms */
        assert(gif->delays_ms[2] == 60);
        assert(gif->delays_ms[3] == 100); /* 1 cs clamped to 100 ms */
        assert(gif->total_duration_ms == 300);

        size_t fb = gif->frame_bytes;
        const uint8_t *fr0 = gif->frames + 0 * fb;
        const uint8_t *fr1 = gif->frames + 1 * fb;
        const uint8_t *fr2 = gif->frames + 2 * fb;
        const uint8_t *fr3 = gif->frames + 3 * fb;

        /* Frame 0: (0,0) blue, (3,3) red */
        assert(fr0[0] == 0 && fr0[1] == 0 && fr0[2] == 200);
        assert(fr0[(3 * 8 + 3) * 3 + 0] == 200 && fr0[(3 * 8 + 3) * 3 + 1] == 0);

        /* Frame 1: (2,2) transparent -> stays red; (3,3) LCT yellow (255,255,0) */
        assert(fr1[(2 * 8 + 2) * 3 + 0] == 200 && fr1[(2 * 8 + 2) * 3 + 1] == 0);
        assert(fr1[(3 * 8 + 3) * 3 + 0] == 255 &&
               fr1[(3 * 8 + 3) * 3 + 1] == 255 &&
               fr1[(3 * 8 + 3) * 3 + 2] == 0);

        /* Frame 2: disposal=3 from Frame 1 restored (3,3) back to red! And (0,0) is green */
        assert(fr2[(3 * 8 + 3) * 3 + 0] == 200 && fr2[(3 * 8 + 3) * 3 + 1] == 0);
        assert(fr2[0] == 0 && fr2[1] == 200 && fr2[2] == 0);

        /* Frame 3: disposal=2 from Frame 2 cleared (0,0) to black! And (7,7) is blue */
        assert(fr3[0] == 0 && fr3[1] == 0 && fr3[2] == 0);
        assert(fr3[(7 * 8 + 7) * 3 + 0] == 0 &&
               fr3[(7 * 8 + 7) * 3 + 1] == 0 &&
               fr3[(7 * 8 + 7) * 3 + 2] == 200);

        gif_free(gif);
        free(bb.buf);
    }

    printf("[PASS] GIF89a decoder (crop, center, mixed axis, LCT, transparency, disposal 1/2/3, interlacing)\n");
}

static void test_animate_http_api(void) {
    MarkeeDisplay disp;
    assert(display_init(&disp, 72, 16, true));
    MarkeeServer *srv = server_start(&disp, "127.0.0.1", 0);
    assert(srv != NULL);
    uint16_t port = server_get_port(srv);
    uint8_t pr, pg, pb;

    /* Build a 3-frame 12x8 animated GIF:
     * Frame 0: red (50 ms), Frame 1: green (60 ms), Frame 2: blue (70 ms), infinite loop.
     * Centered on 72x16 => x=30..41, y=4..11. */
    uint8_t gct[4 * 3] = {0, 0, 0,  255, 0, 0,  0, 255, 0,  0, 0, 255};
    uint8_t p_red[12 * 8], p_grn[12 * 8], p_blu[12 * 8];
    memset(p_red, 1, sizeof(p_red));
    memset(p_grn, 2, sizeof(p_grn));
    memset(p_blu, 3, sizeof(p_blu));

    ByteBuf anim = {0};
    gif_begin(&anim, 12, 8, gct, 1);
    gif_add_netscape(&anim, 0);
    gif_add_frame(&anim, 0, 0, 12, 8, 5, 0, false, 0, false, NULL, -1, p_red);
    gif_add_frame(&anim, 0, 0, 12, 8, 6, 0, false, 0, false, NULL, -1, p_grn);
    gif_add_frame(&anim, 0, 0, 12, 8, 7, 0, false, 0, false, NULL, -1, p_blu);
    gif_end(&anim);

    /* 1. GET /animate before upload -> active:false */
    HttpResp r = do_request(port, "GET", "/animate", NULL, NULL, 0);
    assert(r.status == 200);
    assert(strstr((char *)r.body, "\"active\":false") != NULL);
    free(r.body);

    /* 2. POST /animate -> uploads, stops demo, immediately displays centered frame 0 (red) */
    r = do_request(port, "POST", "/animate", "image/gif", anim.buf, anim.len);
    assert(r.status == 200);
    assert(strstr((char *)r.body, "\"format\":\"gif\"") != NULL);
    assert(strstr((char *)r.body, "\"source_width\":12") != NULL);
    assert(strstr((char *)r.body, "\"source_height\":8") != NULL);
    assert(strstr((char *)r.body, "\"frames\":3") != NULL);
    assert(strstr((char *)r.body, "\"duration_ms\":180") != NULL);
    assert(strstr((char *)r.body, "\"loop\":0") != NULL);
    assert(strstr((char *)r.body, "\"active\":true") != NULL);
    free(r.body);

    assert(!display_is_demo_active(&disp));
    assert(display_is_gif_active(&disp));

    /* Check GET /info reports animation_active:true */
    r = do_request(port, "GET", "/info", NULL, NULL, 0);
    assert(r.status == 200);
    assert(strstr((char *)r.body, "\"animation_active\":true") != NULL);
    free(r.body);

    /* Centered box (30,4) is red; margin (0,0) is black */
    assert(display_get_pixel(&disp, 0, 0, &pr, &pg, &pb) == MARKEE_OK);
    assert(pr == 0 && pg == 0 && pb == 0);
    assert(display_get_pixel(&disp, 30, 4, &pr, &pg, &pb) == MARKEE_OK);
    assert(pr == 255 && pg == 0 && pb == 0);

    /* 3. Advance time via display_tick: 0.0 -> anchor, +55 ms -> frame 1 (green), +60 ms -> frame 2 (blue), +70 ms -> wraps to frame 0 (red) */
    display_tick(&disp, 1.000);
    assert(display_get_pixel(&disp, 30, 4, &pr, &pg, &pb) == MARKEE_OK);
    assert(pr == 255 && pg == 0 && pb == 0);

    display_tick(&disp, 1.055); /* +55 ms >= 50 ms => frame 1 (green) */
    assert(display_get_pixel(&disp, 30, 4, &pr, &pg, &pb) == MARKEE_OK);
    assert(pr == 0 && pg == 255 && pb == 0);

    r = do_request(port, "GET", "/animate", NULL, NULL, 0);
    assert(r.status == 200);
    assert(strstr((char *)r.body, "\"active\":true") != NULL);
    assert(strstr((char *)r.body, "\"current_frame\":1") != NULL);
    free(r.body);

    display_tick(&disp, 1.115); /* +60 ms (accum 65 >= 60) => frame 2 (blue) */
    assert(display_get_pixel(&disp, 30, 4, &pr, &pg, &pb) == MARKEE_OK);
    assert(pr == 0 && pg == 0 && pb == 255);

    display_tick(&disp, 1.185); /* +70 ms (accum 75 >= 70) => wraps to frame 0 (red) */
    assert(display_get_pixel(&disp, 30, 4, &pr, &pg, &pb) == MARKEE_OK);
    assert(pr == 255 && pg == 0 && pb == 0);

    /* 4. DELETE /animate stops playback while keeping current frame on screen */
    r = do_request(port, "DELETE", "/animate", NULL, NULL, 0);
    assert(r.status == 200);
    assert(strstr((char *)r.body, "\"active\":false") != NULL);
    free(r.body);
    assert(!display_is_gif_active(&disp));
    assert(display_get_pixel(&disp, 30, 4, &pr, &pg, &pb) == MARKEE_OK);
    assert(pr == 255 && pg == 0 && pb == 0);

    /* 5. Finite loop override (?loop=1) plays once and stops on the last frame (blue) */
    r = do_request(port, "POST", "/animate?loop=1", "image/gif", anim.buf, anim.len);
    assert(r.status == 200);
    assert(strstr((char *)r.body, "\"loop\":1") != NULL);
    free(r.body);

    display_tick(&disp, 2.000);
    display_tick(&disp, 2.500); /* > 180 ms total -> finishes loop 1, stops on frame 2 (blue) */
    assert(!display_is_gif_active(&disp));
    assert(display_get_pixel(&disp, 30, 4, &pr, &pg, &pb) == MARKEE_OK);
    assert(pr == 0 && pg == 0 && pb == 255);

    /* 6. fill=<color> composites transparent GIF pixels and centered margins over the fill color */
    {
        uint8_t px_t[12 * 8];
        memset(px_t, 0, sizeof(px_t)); /* index 0 = transparent */
        px_t[0] = 1;                   /* (0,0) of GIF = opaque red -> centered at (30,4) */

        ByteBuf tgif = {0};
        gif_begin(&tgif, 12, 8, gct, 1);
        gif_add_netscape(&tgif, 0);
        gif_add_frame(&tgif, 0, 0, 12, 8, 5, 2, true, 0, false, NULL, -1, px_t);
        gif_add_frame(&tgif, 0, 0, 12, 8, 5, 2, true, 0, false, NULL, -1, px_t);
        gif_end(&tgif);

        r = do_request(port, "POST", "/animate?fill=white", "image/gif", tgif.buf, tgif.len);
        assert(r.status == 200);
        assert(strstr((char *)r.body, "\"fill\":\"#ffffff\"") != NULL);
        free(r.body);

        r = do_request(port, "GET", "/animate", NULL, NULL, 0);
        assert(r.status == 200);
        assert(strstr((char *)r.body, "\"fill\":\"#ffffff\"") != NULL);
        free(r.body);

        /* Centered margin (0,0) and transparent GIF pixel (31,4) -> white; opaque (30,4) -> red */
        assert(display_get_pixel(&disp, 0, 0, &pr, &pg, &pb) == MARKEE_OK);
        assert(pr == 255 && pg == 255 && pb == 255);
        assert(display_get_pixel(&disp, 31, 4, &pr, &pg, &pb) == MARKEE_OK);
        assert(pr == 255 && pg == 255 && pb == 255);
        assert(display_get_pixel(&disp, 30, 4, &pr, &pg, &pb) == MARKEE_OK);
        assert(pr == 255 && pg == 0 && pb == 0);

        /* Hex fill color (0x102030) works too */
        r = do_request(port, "POST", "/animate?fill=0x102030&loop=1", "image/gif", tgif.buf, tgif.len);
        assert(r.status == 200);
        assert(strstr((char *)r.body, "\"fill\":\"#102030\"") != NULL);
        free(r.body);
        assert(display_get_pixel(&disp, 31, 4, &pr, &pg, &pb) == MARKEE_OK);
        assert(pr == 0x10 && pg == 0x20 && pb == 0x30);

        /* Invalid fill color -> 400 */
        r = do_request(port, "POST", "/animate?fill=notacolor", "image/gif", tgif.buf, tgif.len);
        assert(r.status == 400);
        free(r.body);

        free(tgif.buf);
    }

    /* 6b. Playback controls: speed=2.0, pause, resume, fit=stretch/contain */
    {
        r = do_request(port, "POST", "/animate?fit=stretch&speed=2.0", "image/gif", anim.buf, anim.len);
        assert(r.status == 200);
        assert(strstr((char *)r.body, "\"speed\":2.00") != NULL);
        free(r.body);
        /* Stretched 12x8 red fills entire 72x16 including corner (0,0) */
        assert(display_get_pixel(&disp, 0, 0, &pr, &pg, &pb) == MARKEE_OK);
        assert(pr == 255 && pg == 0 && pb == 0);

        /* Pause freezes frame 0 even after advancing 200 ms */
        r = do_request(port, "POST", "/animate/pause", NULL, NULL, 0);
        assert(r.status == 200);
        free(r.body);
        display_tick(&disp, 10.0);
        display_tick(&disp, 10.2);
        assert(display_get_pixel(&disp, 0, 0, &pr, &pg, &pb) == MARKEE_OK);
        assert(pr == 255 && pg == 0 && pb == 0);

        /* Resume at 2x speed: 30 ms elapsed -> 60 ms effective >= 50 ms frame 0 -> frame 1 (green) */
        r = do_request(port, "POST", "/animate/resume", NULL, NULL, 0);
        assert(r.status == 200);
        free(r.body);
        display_tick(&disp, 11.000);
        display_tick(&disp, 11.030);
        assert(display_get_pixel(&disp, 0, 0, &pr, &pg, &pb) == MARKEE_OK);
        assert(pr == 0 && pg == 255 && pb == 0);

        /* Live speed change via /animate/speed */
        r = do_request(port, "POST", "/animate/speed?value=0.5", NULL, NULL, 0);
        assert(r.status == 200);
        free(r.body);

        /* Contain fit scales 12x8 to 24x16 centered at x=24..47 -> (0,0) black, (24,0) red */
        r = do_request(port, "POST", "/animate?fit=contain", "image/gif", anim.buf, anim.len);
        assert(r.status == 200);
        free(r.body);
        assert(display_get_pixel(&disp, 0, 0, &pr, &pg, &pb) == MARKEE_OK);
        assert(pr == 0 && pg == 0 && pb == 0);
        assert(display_get_pixel(&disp, 24, 0, &pr, &pg, &pb) == MARKEE_OK);
        assert(pr == 255 && pg == 0 && pb == 0);
    }

    /* 7. Other framebuffer writes (/draw, /clear) automatically stop an active animation */
    r = do_request(port, "POST", "/animate", "image/gif", anim.buf, anim.len);
    assert(r.status == 200);
    free(r.body);
    assert(display_is_gif_active(&disp));

    const char *draw_px = "[{\"op\":\"pixel\",\"x\":0,\"y\":0,\"color\":\"white\"}]";
    r = do_request(port, "POST", "/draw", "application/json", draw_px, strlen(draw_px));
    assert(r.status == 200);
    free(r.body);
    assert(!display_is_gif_active(&disp));

    /* 7. Error handling: empty body, non-GIF, truncated GIF, bad loop param, 405 */
    r = do_request(port, "POST", "/animate", "image/gif", NULL, 0);
    assert(r.status == 400);
    free(r.body);

    const char *not_gif = "not a gif file";
    r = do_request(port, "POST", "/animate", "image/gif", not_gif, strlen(not_gif));
    assert(r.status == 400);
    free(r.body);

    r = do_request(port, "POST", "/animate", "image/gif", anim.buf, 20); /* truncated */
    assert(r.status == 400);
    free(r.body);

    r = do_request(port, "POST", "/animate?loop=-1", "image/gif", anim.buf, anim.len);
    assert(r.status == 400);
    free(r.body);

    const char *patch_req = "PATCH /animate HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
    char *raw = raw_exchange(port, patch_req, strlen(patch_req));
    assert(strncmp(raw, "HTTP/1.1 405", 12) == 0);
    assert(strstr(raw, "\r\nAllow: GET, POST, PUT, DELETE, OPTIONS\r\n") != NULL);
    free(raw);

    free(anim.buf);
    server_stop(srv);
    display_destroy(&disp);
    printf("[PASS] /animate HTTP API (POST/GET/DELETE, timing, looping, stop-on-write, 400/405)\n");
}

static char *encode_base64(const uint8_t *in, size_t len) {
    static const char T[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t out_len = ((len + 2) / 3) * 4;
    char *out = malloc(out_len + 1);
    assert(out != NULL);
    size_t o = 0;
    for (size_t i = 0; i < len; i += 3) {
        uint32_t v = ((uint32_t)in[i] << 16);
        if (i + 1 < len) v |= ((uint32_t)in[i + 1] << 8);
        if (i + 2 < len) v |= (uint32_t)in[i + 2];
        out[o++] = T[(v >> 18) & 0x3F];
        out[o++] = T[(v >> 12) & 0x3F];
        out[o++] = (i + 1 < len) ? T[(v >> 6) & 0x3F] : '=';
        out[o++] = (i + 2 < len) ? T[v & 0x3F] : '=';
    }
    out[o] = '\0';
    return out;
}

static void test_draw_image_op(void) {
    MarkeeDisplay disp;
    assert(display_init(&disp, 72, 16, false));
    MarkeeServer *srv = server_start(&disp, "127.0.0.1", 0);
    assert(srv != NULL);
    uint16_t port = server_get_port(srv);
    uint8_t pr, pg, pb;

    /* 6x6 transparent 2-frame GIF sprite:
     * index 0 = transparent; (0,0) and (5,5) are opaque:
     * Frame 0: red (50 ms), Frame 1: green (60 ms), disposal=2 */
    uint8_t gct[4 * 3] = {0, 0, 0,  255, 0, 0,  0, 255, 0,  0, 0, 255};
    uint8_t f0[6 * 6], f1[6 * 6];
    memset(f0, 0, sizeof(f0));
    memset(f1, 0, sizeof(f1));
    f0[0] = 1; f0[5 * 6 + 5] = 1; /* red */
    f1[0] = 2; f1[5 * 6 + 5] = 2; /* green */

    ByteBuf sprite = {0};
    gif_begin(&sprite, 6, 6, gct, 1);
    gif_add_netscape(&sprite, 0);
    gif_add_frame(&sprite, 0, 0, 6, 6, 5, 2, true, 0, false, NULL, -1, f0);
    gif_add_frame(&sprite, 0, 0, 6, 6, 6, 2, true, 0, false, NULL, -1, f1);
    gif_end(&sprite);

    char *b64 = encode_base64(sprite.buf, sprite.len);

    /* 1. Placed animated GIF without fill over #002040 background + sibling static pixel */
    {
        char *body = malloc(strlen(b64) + 512);
        assert(body != NULL);
        sprintf(body,
                "["
                "{\"op\":\"clear\",\"color\":\"#002040\"},"
                "{\"op\":\"image\",\"x\":4,\"y\":2,\"data\":\"data:image/gif;base64,%s\",\"loop\":0},"
                "{\"op\":\"pixel\",\"x\":30,\"y\":8,\"color\":\"amber\"}"
                "]",
                b64);
        HttpResp r = do_request(port, "POST", "/draw", "application/json", body, strlen(body));
        free(body);
        assert(r.status == 200);
        assert(strstr((char *)r.body, "\"ops\":3") != NULL);
        free(r.body);

        assert(display_is_gif_active(&disp));

        /* Frame 0 immediately visible: opaque (4,2) = red, transparent (5,2) = #002040, sibling (30,8) = amber */
        assert(display_get_pixel(&disp, 4, 2, &pr, &pg, &pb) == MARKEE_OK);
        assert(pr == 255 && pg == 0 && pb == 0);
        assert(display_get_pixel(&disp, 5, 2, &pr, &pg, &pb) == MARKEE_OK);
        assert(pr == 0x00 && pg == 0x20 && pb == 0x40);
        assert(display_get_pixel(&disp, 30, 8, &pr, &pg, &pb) == MARKEE_OK);
        assert(pr == 255 && pg == 191 && pb == 0);

        /* Tick forward 55 ms -> frame 1 (green), transparent pixel & sibling pixel preserved */
        display_tick(&disp, 1.000);
        display_tick(&disp, 1.055);
        assert(display_get_pixel(&disp, 4, 2, &pr, &pg, &pb) == MARKEE_OK);
        assert(pr == 0 && pg == 255 && pb == 0);
        assert(display_get_pixel(&disp, 5, 2, &pr, &pg, &pb) == MARKEE_OK);
        assert(pr == 0x00 && pg == 0x20 && pb == 0x40);
        assert(display_get_pixel(&disp, 30, 8, &pr, &pg, &pb) == MARKEE_OK);
        assert(pr == 255 && pg == 191 && pb == 0);
    }

    /* 2. Placed GIF with fill="white" and loop=1 + negative x clipping */
    {
        char *body = malloc(strlen(b64) + 512);
        assert(body != NULL);
        sprintf(body,
                "["
                "{\"op\":\"clear\",\"color\":\"#001020\"},"
                "{\"op\":\"image\",\"x\":-2,\"y\":3,\"data\":\"%s\",\"loop\":1,\"fill\":\"white\"}"
                "]",
                b64);
        HttpResp r = do_request(port, "POST", "/draw", "application/json", body, strlen(body));
        free(body);
        assert(r.status == 200);
        free(r.body);

        /* x=-2..3, y=3..8 -> visible x=0..3, y=3..8:
         * source (2,0) -> (0,3) is transparent => white fill!
         * source (5,5) -> (3,8) is opaque => red (frame 0)!
         * outside rect (4,3) => #001020! */
        assert(display_get_pixel(&disp, 0, 3, &pr, &pg, &pb) == MARKEE_OK);
        assert(pr == 255 && pg == 255 && pb == 255);
        assert(display_get_pixel(&disp, 3, 8, &pr, &pg, &pb) == MARKEE_OK);
        assert(pr == 255 && pg == 0 && pb == 0);
        assert(display_get_pixel(&disp, 4, 3, &pr, &pg, &pb) == MARKEE_OK);
        assert(pr == 0x00 && pg == 0x10 && pb == 0x20);

        /* Finish single loop (> 110 ms) -> stops on frame 1 (green at (3,8), white at (0,3)) */
        display_tick(&disp, 2.000);
        display_tick(&disp, 2.300);
        assert(!display_is_gif_active(&disp));
        assert(display_get_pixel(&disp, 3, 8, &pr, &pg, &pb) == MARKEE_OK);
        assert(pr == 0 && pg == 255 && pb == 0);
        assert(display_get_pixel(&disp, 0, 3, &pr, &pg, &pb) == MARKEE_OK);
        assert(pr == 255 && pg == 255 && pb == 255);
    }

    /* 3. Two simultaneous animated GIFs with different loop counts + scrolling text */
    {
        char *body = malloc(strlen(b64) * 2 + 512);
        assert(body != NULL);
        sprintf(body,
                "["
                "{\"op\":\"clear\"},"
                "{\"op\":\"image\",\"x\":2,\"y\":5,\"data\":\"%s\",\"loop\":1,\"fill\":[10,20,30]},"
                "{\"op\":\"image\",\"x\":60,\"y\":5,\"data\":\"%s\",\"loop\":0},"
                "{\"op\":\"text\",\"x\":20,\"y\":0,\"text\":\"HI\",\"color\":\"white\",\"scroll\":true,\"speed\":20}"
                "]",
                b64, b64);
        HttpResp r = do_request(port, "POST", "/draw", "application/json", body, strlen(body));
        free(body);
        assert(r.status == 200);
        free(r.body);

        display_tick(&disp, 3.000);
        /* Advance 130 ms: left GIF finishes loop 1 (holds green), right GIF wraps to frame 0 (red) */
        display_tick(&disp, 3.130);
        assert(display_is_gif_active(&disp));
        assert(display_get_pixel(&disp, 2, 5, &pr, &pg, &pb) == MARKEE_OK);
        assert(pr == 0 && pg == 255 && pb == 0); /* left GIF holds final frame (green) */
        assert(display_get_pixel(&disp, 3, 5, &pr, &pg, &pb) == MARKEE_OK);
        assert(pr == 10 && pg == 20 && pb == 30); /* left GIF [10,20,30] fill */
        assert(display_get_pixel(&disp, 60, 5, &pr, &pg, &pb) == MARKEE_OK);
        assert(pr == 255 && pg == 0 && pb == 0); /* right GIF wrapped back to frame 0 (red) */
    }

    /* 4. PNG support: RGBA alpha blending over canvas & over fill, negative x clipping, loop ignored */
    {
        /* 4x2 RGBA PNG:
         * (0,0) = opaque red (255,0,0,255)
         * (1,0) = transparent (0,0,0,0)
         * (2,0) = ~50% green (0,255,0,128)
         * (3,0) = opaque blue (0,0,255,255) */
        uint8_t png_rgba[4 * 2 * 4] = {
            255, 0, 0, 255,    0, 0, 0, 0,      0, 255, 0, 128,    0, 0, 255, 255,
            0, 0, 0, 0,        255, 255, 0, 255, 0, 0, 0, 0,       255, 0, 255, 255
        };
        uint8_t *png_raw = NULL;
        size_t png_len = 0;
        assert(png_encode(png_rgba, 4, 2, 4, &png_raw, &png_len));
        assert(png_raw != NULL && png_len > 0);
        char *png_b64 = encode_base64(png_raw, png_len);
        free(png_raw);

        /* 4a. PNG without fill over #0000c8 blue background, with 'loop' accidentally specified */
        char *body = malloc(strlen(png_b64) + 512);
        assert(body != NULL);
        sprintf(body,
                "["
                "{\"op\":\"clear\",\"color\":\"#0000c8\"},"
                "{\"op\":\"image\",\"x\":10,\"y\":4,\"data\":\"data:image/png;base64,%s\",\"loop\":5}"
                "]",
                png_b64);
        HttpResp r = do_request(port, "POST", "/draw", "application/json", body, strlen(body));
        free(body);
        assert(r.status == 200);
        free(r.body);
        assert(!display_is_gif_active(&disp)); /* PNG is static */

        /* (10,4) opaque red */
        assert(display_get_pixel(&disp, 10, 4, &pr, &pg, &pb) == MARKEE_OK);
        assert(pr == 255 && pg == 0 && pb == 0);
        /* (11,4) transparent -> underlying #0000c8 */
        assert(display_get_pixel(&disp, 11, 4, &pr, &pg, &pb) == MARKEE_OK);
        assert(pr == 0 && pg == 0 && pb == 0xc8);
        /* (12,4) 50% green (a=128) over #0000c8 -> g ~ 128, b ~ 100 */
        assert(display_get_pixel(&disp, 12, 4, &pr, &pg, &pb) == MARKEE_OK);
        assert(pr == 0 && pg >= 127 && pg <= 129 && pb >= 99 && pb <= 101);
        /* (13,4) opaque blue */
        assert(display_get_pixel(&disp, 13, 4, &pr, &pg, &pb) == MARKEE_OK);
        assert(pr == 0 && pg == 0 && pb == 255);

        /* 4b. PNG with fill="white" and negative x clipping; outside rect stays black */
        body = malloc(strlen(png_b64) + 512);
        assert(body != NULL);
        sprintf(body,
                "["
                "{\"op\":\"clear\"},"
                "{\"op\":\"image\",\"x\":-1,\"y\":2,\"data\":\"%s\",\"fill\":\"white\",\"loop\":\"ignored\"}"
                "]",
                png_b64);
        r = do_request(port, "POST", "/draw", "application/json", body, strlen(body));
        free(body);
        assert(r.status == 200);
        free(r.body);

        /* x=-1 clips col 0; col 1 (transparent) lands at (0,2) => white fill */
        assert(display_get_pixel(&disp, 0, 2, &pr, &pg, &pb) == MARKEE_OK);
        assert(pr == 255 && pg == 255 && pb == 255);
        /* col 2 (green a=128) lands at (1,2) => blended with white (r~127, g=255, b~127) */
        assert(display_get_pixel(&disp, 1, 2, &pr, &pg, &pb) == MARKEE_OK);
        assert(pr >= 126 && pr <= 128 && pg == 255 && pb >= 126 && pb <= 128);
        /* col 3 (blue) lands at (2,2) => opaque blue */
        assert(display_get_pixel(&disp, 2, 2, &pr, &pg, &pb) == MARKEE_OK);
        assert(pr == 0 && pg == 0 && pb == 255);
        /* (3,2) outside PNG rect => black */
        assert(display_get_pixel(&disp, 3, 2, &pr, &pg, &pb) == MARKEE_OK);
        assert(pr == 0 && pg == 0 && pb == 0);

        free(png_b64);
    }

    /* 5. Validation errors and atomic rollback */
    {
        /* Restore an active animated GIF to verify rollback preserves it */
        char *setup = malloc(strlen(b64) + 128);
        assert(setup != NULL);
        sprintf(setup, "[{\"op\":\"clear\"},{\"op\":\"image\",\"data\":\"%s\"}]", b64);
        HttpResp r = do_request(port, "POST", "/draw", "application/json", setup, strlen(setup));
        assert(r.status == 200);
        free(r.body);
        free(setup);
        assert(display_is_gif_active(&disp));

        /* Old 'gif' op name is no longer accepted */
        char *old_op = malloc(strlen(b64) + 128);
        assert(old_op != NULL);
        sprintf(old_op, "[{\"op\":\"gif\",\"data\":\"%s\"}]", b64);
        r = do_request(port, "POST", "/draw", "application/json", old_op, strlen(old_op));
        assert(r.status == 400);
        free(r.body);
        free(old_op);

        r = do_request(port, "POST", "/draw", "application/json",
                       "[{\"op\":\"image\"}]", strlen("[{\"op\":\"image\"}]"));
        assert(r.status == 400);
        free(r.body);

        r = do_request(port, "POST", "/draw", "application/json",
                       "[{\"op\":\"image\",\"data\":\"!!!not-base64!!!\"}]",
                       strlen("[{\"op\":\"image\",\"data\":\"!!!not-base64!!!\"}]"));
        assert(r.status == 400);
        free(r.body);

        /* Valid base64 ("hello world") but neither PNG nor GIF -> 400 */
        r = do_request(port, "POST", "/draw", "application/json",
                       "[{\"op\":\"image\",\"data\":\"aGVsbG8gd29ybGQ=\"}]",
                       strlen("[{\"op\":\"image\",\"data\":\"aGVsbG8gd29ybGQ=\"}]"));
        assert(r.status == 400);
        free(r.body);

        char *bad_loop = malloc(strlen(b64) + 128);
        assert(bad_loop != NULL);
        sprintf(bad_loop, "[{\"op\":\"image\",\"data\":\"%s\",\"loop\":-2}]", b64);
        r = do_request(port, "POST", "/draw", "application/json", bad_loop, strlen(bad_loop));
        assert(r.status == 400);
        free(r.body);
        free(bad_loop);

        char *bad_fill = malloc(strlen(b64) + 128);
        assert(bad_fill != NULL);
        sprintf(bad_fill, "[{\"op\":\"image\",\"data\":\"%s\",\"fill\":\"notacolor\"}]", b64);
        r = do_request(port, "POST", "/draw", "application/json", bad_fill, strlen(bad_fill));
        assert(r.status == 400);
        free(r.body);
        free(bad_fill);

        /* Atomic rollback: valid image followed by unknown op leaves previous active GIF intact */
        char *rollback = malloc(strlen(b64) + 128);
        assert(rollback != NULL);
        sprintf(rollback, "[{\"op\":\"clear\"},{\"op\":\"image\",\"data\":\"%s\"},{\"op\":\"nope\"}]", b64);
        r = do_request(port, "POST", "/draw", "application/json", rollback, strlen(rollback));
        assert(r.status == 400);
        free(r.body);
        free(rollback);
        assert(display_is_gif_active(&disp));
    }

    free(b64);
    free(sprite.buf);
    server_stop(srv);
    display_destroy(&disp);
    printf("[PASS] POST /draw 'image' op (PNG + GIF, alpha/fill, x/y clipping, loop, multi-GIF + scroll, atomic)\n");
}

static void test_events_api(void) {
    MarkeeDisplay disp;
    assert(display_init(&disp, 72, 16, false));
    MarkeeServer *srv = server_start(&disp, "127.0.0.1", 0);
    assert(srv != NULL);
    uint16_t port = server_get_port(srv);

    /* 1. Trigger a frame write + simulated click & button events */
    HttpResp r = do_request(port, "POST", "/fill?color=amber", NULL, NULL, 0);
    assert(r.status == 200);
    free(r.body);

    display_push_event(&disp, MARKEE_EVT_CLICK, 12, 7, "left");

    const char *btn_body = "{\"type\":\"button\",\"detail\":\"bezel\"}";
    r = do_request(port, "POST", "/events", "application/json", btn_body, strlen(btn_body));
    assert(r.status == 200);
    free(r.body);

    /* 2. GET /events returns all 3 events in order */
    r = do_request(port, "GET", "/events", NULL, NULL, 0);
    assert(r.status == 200);
    assert(strstr((char *)r.body, "\"type\":\"frame\"") != NULL);
    assert(strstr((char *)r.body, "\"type\":\"click\",\"x\":12,\"y\":7,\"detail\":\"left\"") != NULL);
    assert(strstr((char *)r.body, "\"type\":\"button\",\"detail\":\"bezel\"") != NULL);
    free(r.body);

    /* 3. GET /events?since=2 returns only event #3 */
    r = do_request(port, "GET", "/events?since=2", NULL, NULL, 0);
    assert(r.status == 200);
    assert(strstr((char *)r.body, "\"type\":\"click\"") == NULL);
    assert(strstr((char *)r.body, "\"type\":\"button\",\"detail\":\"bezel\"") != NULL);
    free(r.body);

    /* 4. SSE streaming mode (?stream=1&max=2) emits text/event-stream chunks and closes */
    const char *sse_req = "GET /events?stream=1&since=1&max=2 HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
    char *raw = raw_exchange(port, sse_req, strlen(sse_req));
    assert(strstr(raw, "Content-Type: text/event-stream") != NULL);
    assert(strstr(raw, "event: click\ndata: ") != NULL);
    assert(strstr(raw, "event: button\ndata: ") != NULL);
    free(raw);

    /* 5. Invalid params -> 400 */
    r = do_request(port, "GET", "/events?wait=99999", NULL, NULL, 0);
    assert(r.status == 400);
    free(r.body);

    /* 6. Idle dimming / night mode (/idle) */
    const char *idle_cfg = "{\"timeout_sec\":10,\"brightness\":15}";
    r = do_request(port, "POST", "/idle", "application/json", idle_cfg, strlen(idle_cfg));
    assert(r.status == 200);
    assert(strstr((char *)r.body, "\"enabled\":true") != NULL);
    free(r.body);

    uint8_t snap[MARKEE_FRAME_BYTES];
    uint8_t eff_b = 0;
    display_tick(&disp, 1.0);
    assert(display_snapshot(&disp, snap, sizeof(snap), &eff_b) && eff_b == 100);

    display_tick(&disp, 12.5); /* > 10s + 1s fade -> dimmed to 15 */
    assert(display_snapshot(&disp, snap, sizeof(snap), &eff_b) && eff_b == 15);

    r = do_request(port, "GET", "/idle", NULL, NULL, 0);
    assert(r.status == 200);
    assert(strstr((char *)r.body, "\"dimmed\":true") != NULL);
    free(r.body);

    /* API write wakes display back to full brightness */
    r = do_request(port, "POST", "/fill?color=green", NULL, NULL, 0);
    assert(r.status == 200);
    free(r.body);
    assert(display_snapshot(&disp, snap, sizeof(snap), &eff_b) && eff_b == 100);

    /* DELETE /idle disables dimming */
    r = do_request(port, "DELETE", "/idle", NULL, NULL, 0);
    assert(r.status == 200);
    free(r.body);
    display_tick(&disp, 50.0);
    assert(display_snapshot(&disp, snap, sizeof(snap), &eff_b) && eff_b == 100);

    server_stop(srv);
    display_destroy(&disp);
    printf("[PASS] /events API & /idle dimming (ring buffer, SSE stream, night mode wake)\n");
}

static void test_notify_ttl_api(void) {
    MarkeeDisplay disp;
    assert(display_init(&disp, 72, 16, false));
    MarkeeAudio *audio = audio_create(false);
    assert(audio != NULL);
    MarkeeServer *srv = server_start_ex(&disp, audio, "127.0.0.1", 0, NULL);
    assert(srv != NULL);
    uint16_t port = server_get_port(srv);
    uint8_t pr, pg, pb;

    /* 1. Establish base display (solid blue) */
    HttpResp r = do_request(port, "POST", "/fill?color=blue", NULL, NULL, 0);
    assert(r.status == 200);
    free(r.body);
    display_tick(&disp, 1.0);
    assert(display_get_pixel(&disp, 0, 0, &pr, &pg, &pb) == MARKEE_OK);
    assert(pr == 0 && pg == 0 && pb == 255);

    /* 2. POST /notify with JSON banner + ttl=3 + sound=chime */
    const char *notif = "{\"text\":\"OK\",\"color\":\"white\",\"bg\":\"#004000\",\"border\":\"green\",\"ttl\":3,\"sound\":\"chime\"}";
    r = do_request(port, "POST", "/notify", "application/json", notif, strlen(notif));
    assert(r.status == 200);
    assert(strstr((char *)r.body, "\"ttl_sec\":3.00") != NULL);
    free(r.body);
    assert(audio_get_last_alert_id(audio) == 2);

    /* Notification border (green) visible at (0,0) */
    assert(display_get_pixel(&disp, 0, 0, &pr, &pg, &pb) == MARKEE_OK);
    assert(pr == 0 && pg == 255 && pb == 0);

    /* GET /notify reports active */
    r = do_request(port, "GET", "/notify", NULL, NULL, 0);
    assert(r.status == 200);
    assert(strstr((char *)r.body, "\"active\":true") != NULL);
    free(r.body);

    /* Still active at t=3.5 (2.5s elapsed) */
    display_tick(&disp, 3.5);
    assert(display_get_pixel(&disp, 0, 0, &pr, &pg, &pb) == MARKEE_OK);
    assert(pr == 0 && pg == 255 && pb == 0);

    /* Auto-restores original blue display at t=4.1 (>3.0s elapsed) */
    display_tick(&disp, 4.1);
    assert(display_get_pixel(&disp, 0, 0, &pr, &pg, &pb) == MARKEE_OK);
    assert(pr == 0 && pg == 0 && pb == 255);

    /* 3. POST /draw?ttl=2 + early DELETE /notify restore */
    const char *temp_draw = "[{\"op\":\"clear\",\"color\":\"red\"}]";
    r = do_request(port, "POST", "/draw?ttl=2", "application/json", temp_draw, strlen(temp_draw));
    assert(r.status == 200);
    free(r.body);
    assert(display_get_pixel(&disp, 0, 0, &pr, &pg, &pb) == MARKEE_OK);
    assert(pr == 255 && pg == 0 && pb == 0);

    r = do_request(port, "DELETE", "/notify", NULL, NULL, 0);
    assert(r.status == 200);
    assert(strstr((char *)r.body, "\"dismissed\":true") != NULL);
    free(r.body);
    assert(display_get_pixel(&disp, 0, 0, &pr, &pg, &pb) == MARKEE_OK);
    assert(pr == 0 && pg == 0 && pb == 255);

    server_stop(srv);
    audio_destroy(audio);
    display_destroy(&disp);
    printf("[PASS] transient notifications (POST /notify, POST /draw?ttl, auto-restore, DELETE /notify)\n");
}

static void test_draw_clear_after_api(void) {
    MarkeeDisplay disp;
    assert(display_init(&disp, 72, 16, false));
    MarkeeAudio *audio = audio_create(false);
    assert(audio != NULL);
    MarkeeServer *srv = server_start_ex(&disp, audio, "127.0.0.1", 0, NULL);
    assert(srv != NULL);
    uint16_t port = server_get_port(srv);
    uint8_t pr, pg, pb;

    /* 1. Start with solid blue, then POST /draw?clear_after=3 (solid red) */
    HttpResp r = do_request(port, "POST", "/fill?color=blue", NULL, NULL, 0);
    assert(r.status == 200);
    free(r.body);
    display_tick(&disp, 1.0);

    const char *red_draw = "[{\"op\":\"clear\",\"color\":\"red\"}]";
    r = do_request(port, "POST", "/draw?clear_after=3", "application/json", red_draw, strlen(red_draw));
    assert(r.status == 200);
    assert(strstr((char *)r.body, "\"clear_after_sec\":3.00") != NULL);
    free(r.body);

    /* Non-drawing requests must NOT cancel clear_after */
    r = do_request(port, "POST", "/alert/ding", NULL, NULL, 0);
    assert(r.status == 200);
    free(r.body);
    r = do_request(port, "POST", "/brightness?value=80", NULL, NULL, 0);
    assert(r.status == 200);
    free(r.body);
    r = do_request(port, "GET", "/info", NULL, NULL, 0);
    assert(r.status == 200);
    free(r.body);

    /* Invalid /draw (400) must NOT cancel clear_after */
    const char *bad_draw = "[{\"op\":\"bogus\"}]";
    r = do_request(port, "POST", "/draw", "application/json", bad_draw, strlen(bad_draw));
    assert(r.status == 400);
    free(r.body);

    /* Still red before expiry */
    display_tick(&disp, 3.5);
    assert(display_get_pixel(&disp, 0, 0, &pr, &pg, &pb) == MARKEE_OK);
    assert(pr == 255 && pg == 0 && pb == 0);

    /* Clears to black (NOT previous blue) after expiry */
    display_tick(&disp, 4.1);
    assert(display_get_pixel(&disp, 0, 0, &pr, &pg, &pb) == MARKEE_OK);
    assert(pr == 0 && pg == 0 && pb == 0);

    /* 2. Subsequent /draw cancels clear_after */
    r = do_request(port, "POST", "/draw?clear_after=2", "application/json", red_draw, strlen(red_draw));
    assert(r.status == 200);
    free(r.body);
    const char *green_draw = "[{\"op\":\"clear\",\"color\":\"green\"}]";
    r = do_request(port, "POST", "/draw", "application/json", green_draw, strlen(green_draw));
    assert(r.status == 200);
    free(r.body);
    display_tick(&disp, 10.0);
    assert(display_get_pixel(&disp, 0, 0, &pr, &pg, &pb) == MARKEE_OK);
    assert(pr == 0 && pg == 255 && pb == 0);

    /* 3. Subsequent /fill, /pixel, /frame.rgb, /demo on all cancel clear_after */
    r = do_request(port, "POST", "/draw?clear_after=2", "application/json", red_draw, strlen(red_draw));
    assert(r.status == 200);
    free(r.body);
    r = do_request(port, "POST", "/fill?color=blue", NULL, NULL, 0);
    assert(r.status == 200);
    free(r.body);
    display_tick(&disp, 15.0);
    assert(display_get_pixel(&disp, 0, 0, &pr, &pg, &pb) == MARKEE_OK);
    assert(pr == 0 && pg == 0 && pb == 255);

    r = do_request(port, "POST", "/draw?clear_after=2", "application/json", red_draw, strlen(red_draw));
    assert(r.status == 200);
    free(r.body);
    r = do_request(port, "POST", "/pixel?x=0&y=0&color=white", NULL, NULL, 0);
    assert(r.status == 200);
    free(r.body);
    display_tick(&disp, 20.0);
    assert(display_get_pixel(&disp, 0, 0, &pr, &pg, &pb) == MARKEE_OK);
    assert(pr == 255 && pg == 255 && pb == 255);

    r = do_request(port, "POST", "/draw?clear_after=2", "application/json", red_draw, strlen(red_draw));
    assert(r.status == 200);
    free(r.body);
    uint8_t *raw = malloc(disp.frame_bytes);
    assert(raw != NULL);
    memset(raw, 42, disp.frame_bytes);
    r = do_request(port, "POST", "/frame.rgb", "application/octet-stream", raw, disp.frame_bytes);
    free(raw);
    assert(r.status == 200);
    free(r.body);
    display_tick(&disp, 25.0);
    assert(display_get_pixel(&disp, 0, 0, &pr, &pg, &pb) == MARKEE_OK);
    assert(pr == 42 && pg == 42 && pb == 42);

    r = do_request(port, "POST", "/draw?clear_after=2", "application/json", red_draw, strlen(red_draw));
    assert(r.status == 200);
    free(r.body);
    r = do_request(port, "POST", "/demo?enabled=true", NULL, NULL, 0);
    assert(r.status == 200);
    free(r.body);
    display_tick(&disp, 30.0);
    assert(display_is_demo_active(&disp));

    /* 4. Scrolling text with clear_after stops scrolling and clears to black */
    const char *scroll_draw = "[{\"op\":\"clear\"},{\"op\":\"text\",\"x\":0,\"y\":4,\"text\":\"LONG SCROLLING STATUS LINE FOR CLEAR TEST\",\"color\":\"white\",\"scroll\":true,\"speed\":20}]";
    r = do_request(port, "POST", "/draw?clear_after=2", "application/json", scroll_draw, strlen(scroll_draw));
    assert(r.status == 200);
    free(r.body);
    display_tick(&disp, 31.0);
    display_tick(&disp, 33.0);
    /* Verify entire framebuffer is black and scrolling stopped */
    uint8_t *snap = malloc(disp.frame_bytes);
    assert(snap != NULL);
    assert(display_get_raw_rgb(&disp, snap, disp.frame_bytes));
    for (size_t i = 0; i < disp.frame_bytes; i++) {
        assert(snap[i] == 0);
    }
    free(snap);

    /* 5. clear_after=0 disables auto-clear */
    r = do_request(port, "POST", "/draw?clear_after=0", "application/json", red_draw, strlen(red_draw));
    assert(r.status == 200);
    assert(strstr((char *)r.body, "clear_after_sec") == NULL);
    free(r.body);
    display_tick(&disp, 100.0);
    assert(display_get_pixel(&disp, 0, 0, &pr, &pg, &pb) == MARKEE_OK);
    assert(pr == 255 && pg == 0 && pb == 0);

    /* 6. Validation errors */
    const char *bad_urls[] = {
        "/draw?clear_after=-1",
        "/draw?clear_after=nan",
        "/draw?clear_after=86401",
        "/draw?clear_after=abc",
        "/draw?ttl=5&clear_after=5"
    };
    for (size_t i = 0; i < sizeof(bad_urls) / sizeof(bad_urls[0]); i++) {
        r = do_request(port, "POST", bad_urls[i], "application/json", red_draw, strlen(red_draw));
        assert(r.status == 400);
        free(r.body);
    }

    server_stop(srv);
    audio_destroy(audio);
    display_destroy(&disp);
    printf("[PASS] POST /draw?clear_after (auto-clear, cancel on write, scroll stop, validation)\n");
}

static void test_widgets_api(void) {
    MarkeeDisplay disp;
    assert(display_init(&disp, 72, 16, false));
    MarkeeServer *srv = server_start(&disp, "127.0.0.1", 0);
    assert(srv != NULL);
    uint16_t port = server_get_port(srv);
    uint8_t pr, pg, pb;

    /* 1. progress bar at 50% (0.5) */
    const char *prog = "[{\"op\":\"clear\"},{\"op\":\"progress\",\"x\":0,\"y\":6,\"w\":40,\"h\":4,\"value\":0.5,\"color\":\"green\",\"bg\":\"#101010\"}]";
    HttpResp r = do_request(port, "POST", "/draw", "application/json", prog, strlen(prog));
    assert(r.status == 200);
    free(r.body);
    assert(display_get_pixel(&disp, 10, 7, &pr, &pg, &pb) == MARKEE_OK);
    assert(pr == 0 && pg == 255 && pb == 0);
    assert(display_get_pixel(&disp, 30, 7, &pr, &pg, &pb) == MARKEE_OK);
    assert(pr == 0x10 && pg == 0x10 && pb == 0x10);

    /* 2. sparkline */
    const char *spark = "[{\"op\":\"clear\"},{\"op\":\"sparkline\",\"x\":0,\"y\":0,\"w\":72,\"h\":16,\"values\":[0,50,100],\"color\":\"cyan\"}]";
    r = do_request(port, "POST", "/draw", "application/json", spark, strlen(spark));
    assert(r.status == 200);
    free(r.body);
    /* Start at (0,15) and peak at (71,0) are cyan */
    assert(display_get_pixel(&disp, 0, 15, &pr, &pg, &pb) == MARKEE_OK);
    assert(pr == 0 && pg == 255 && pb == 255);
    assert(display_get_pixel(&disp, 71, 0, &pr, &pg, &pb) == MARKEE_OK);
    assert(pr == 0 && pg == 255 && pb == 255);

    /* 3. autonomous clock renders lit pixels */
    const char *clk = "[{\"op\":\"clear\"},{\"op\":\"clock\",\"color\":\"warmwhite\"}]";
    r = do_request(port, "POST", "/draw", "application/json", clk, strlen(clk));
    assert(r.status == 200);
    free(r.body);
    display_tick(&disp, 1.0);
    int lit = 0;
    for (int y = 0; y < 16; y++)
        for (int x = 0; x < 72; x++) {
            display_get_pixel(&disp, x, y, &pr, &pg, &pb);
            if (pr || pg || pb) lit++;
        }
    assert(lit > 30);

    /* 4. autonomous countdown with bar & sound on completion */
    const char *cd = "[{\"op\":\"clear\"},{\"op\":\"countdown\",\"seconds\":3,\"color\":\"amber\",\"done_color\":\"lime\",\"done_text\":\"DONE\",\"bar\":true,\"sound\":\"bell\"}]";
    r = do_request(port, "POST", "/draw", "application/json", cd, strlen(cd));
    assert(r.status == 200);
    free(r.body);

    display_tick(&disp, 10.0);
    assert(display_take_pending_alert(&disp) == 0);
    /* Progress bar at bottom row (y=15) is lit at x=0 */
    assert(display_get_pixel(&disp, 0, 15, &pr, &pg, &pb) == MARKEE_OK);
    assert(pr == 255 && pg == 191 && pb == 0);

    /* Advance 3.5s -> countdown completes, queues alert sound 3 ('bell') */
    display_tick(&disp, 13.5);
    assert(display_take_pending_alert(&disp) == 3);
    assert(display_take_pending_alert(&disp) == 0); /* drained once */

    /* 4b. static ops after a widget in the same batch survive the widget's ticks */
    const char *cd_then_rect = "[{\"op\":\"clear\"},{\"op\":\"countdown\",\"seconds\":60,\"x\":40,\"y\":0},"
                               "{\"op\":\"rect\",\"x\":0,\"y\":10,\"w\":4,\"h\":4,\"fill\":\"red\"}]";
    r = do_request(port, "POST", "/draw", "application/json", cd_then_rect, strlen(cd_then_rect));
    assert(r.status == 200);
    free(r.body);
    display_tick(&disp, 14.0);
    display_tick(&disp, 15.5);
    assert(display_get_pixel(&disp, 1, 11, &pr, &pg, &pb) == MARKEE_OK);
    assert(pr == 255 && pg == 0 && pb == 0);

    /* 5. Scene transitions (fade, wipe, center-out, then every other type in a table) */
    {
        r = do_request(port, "POST", "/fill?color=red", NULL, NULL, 0);
        assert(r.status == 200);
        free(r.body);
        display_tick(&disp, 20.0);

        const char *to_blue = "[{\"op\":\"clear\",\"color\":\"blue\"}]";
        r = do_request(port, "POST", "/draw?transition=fade&transition_ms=200",
                       "application/json", to_blue, strlen(to_blue));
        assert(r.status == 200);
        free(r.body);

        /* Halfway through 200ms fade: pixel (0,0) blends ~128 red + ~128 blue */
        uint8_t snap[MARKEE_FRAME_BYTES];
        display_tick(&disp, 20.1);
        assert(display_get_raw_rgb(&disp, snap, sizeof(snap)));
        assert(snap[0] >= 120 && snap[0] <= 136 && snap[1] == 0 && snap[2] >= 120 && snap[2] <= 136);

        /* After 200ms fade completes: pure blue */
        display_tick(&disp, 20.25);
        assert(display_get_raw_rgb(&disp, snap, sizeof(snap)));
        assert(snap[0] == 0 && snap[1] == 0 && snap[2] == 255);

        /* Wipe transition halfway: left half new (green), right half old (blue) */
        const char *to_green = "[{\"op\":\"clear\",\"color\":\"green\"}]";
        r = do_request(port, "POST", "/draw?transition=wipe&transition_ms=200",
                       "application/json", to_green, strlen(to_green));
        assert(r.status == 200);
        free(r.body);
        display_tick(&disp, 20.35);
        assert(display_get_raw_rgb(&disp, snap, sizeof(snap)));
        assert(snap[0] == 0 && snap[1] == 255 && snap[2] == 0);                     /* x=0 -> green */
        assert(snap[71 * 3 + 0] == 0 && snap[71 * 3 + 1] == 0 && snap[71 * 3 + 2] == 255); /* x=71 -> blue */

        /* Center-out halfway: center already new (red), corners still old (green) */
        display_tick(&disp, 20.5); /* finish the wipe */
        const char *to_red = "[{\"op\":\"clear\",\"color\":\"red\"}]";
        r = do_request(port, "POST", "/draw?transition=center-out&transition_ms=200",
                       "application/json", to_red, strlen(to_red));
        assert(r.status == 200);
        free(r.body);
        display_tick(&disp, 20.6);
        assert(display_get_raw_rgb(&disp, snap, sizeof(snap)));
        size_t mid = ((size_t)8 * 72 + 36) * 3;
        assert(snap[mid] == 255 && snap[mid + 1] == 0 && snap[mid + 2] == 0);      /* (36,8) -> red */
        assert(snap[0] == 0 && snap[1] == 255 && snap[2] == 0);                    /* (0,0) -> green */
        size_t last = ((size_t)15 * 72 + 71) * 3;
        assert(snap[last] == 0 && snap[last + 1] == 255 && snap[last + 2] == 0);   /* (71,15) -> green */
        display_tick(&disp, 20.75);
        assert(display_get_raw_rgb(&disp, snap, sizeof(snap)));
        assert(snap[0] == 255 && snap[last] == 255 && snap[last + 1] == 0);        /* done -> all red */

        /* Directional and pattern transitions, red -> blue, sampled at t=0.5.
         * want: 't' = pixel shows the new frame, 'f' = still the old frame. */
        {
            struct { const char *name; int n; int x[4]; int y[4]; const char *want; } tc[] = {
                {"slide-right", 2, {0, 71},        {8, 8},        "tf"},
                {"slide-down",  2, {0, 0},         {0, 15},       "tf"},
                {"wipe-right",  2, {0, 71},        {8, 8},        "tf"},
                {"wipe-left",   2, {71, 0},        {8, 8},        "tf"},
                {"wipe-up",     2, {0, 0},         {15, 0},       "tf"},
                {"wipe-down",   2, {0, 0},         {0, 15},       "tf"},
                {"split",       3, {36, 0, 71},    {8, 8, 8},     "tff"},
                {"blinds",      4, {0, 7, 64, 71}, {8, 8, 8, 8},  "tftf"},
                {"dissolve",    0, {0},            {0},           ""},
                {"dip",         0, {0},            {0},           ""},
            };
            const char *to_red2 = "[{\"op\":\"clear\",\"color\":\"red\"}]";
            const char *to_blue2 = "[{\"op\":\"clear\",\"color\":\"blue\"}]";
            double now = 21.0;
            for (size_t k = 0; k < sizeof(tc) / sizeof(tc[0]); k++, now += 1.0) {
                r = do_request(port, "POST", "/draw", "application/json", to_red2, strlen(to_red2));
                assert(r.status == 200);
                free(r.body);
                display_tick(&disp, now);
                char path[96];
                snprintf(path, sizeof(path), "/draw?transition=%s&transition_ms=200", tc[k].name);
                r = do_request(port, "POST", path, "application/json", to_blue2, strlen(to_blue2));
                assert(r.status == 200);
                free(r.body);
                display_tick(&disp, now + 0.1);
                assert(display_get_raw_rgb(&disp, snap, sizeof(snap)));
                for (int p = 0; p < tc[k].n; p++) {
                    size_t i = ((size_t)tc[k].y[p] * 72 + (size_t)tc[k].x[p]) * 3;
                    bool is_new = snap[i] == 0 && snap[i + 1] == 0 && snap[i + 2] == 255;
                    bool is_old = snap[i] == 255 && snap[i + 1] == 0 && snap[i + 2] == 0;
                    if (!(tc[k].want[p] == 't' ? is_new : is_old)) {
                        fprintf(stderr, "transition %s: pixel (%d,%d) = %u,%u,%u, want %s\n",
                                tc[k].name, tc[k].x[p], tc[k].y[p], snap[i], snap[i + 1], snap[i + 2],
                                tc[k].want[p] == 't' ? "new" : "old");
                        assert(0);
                    }
                }
                if (strcmp(tc[k].name, "dissolve") == 0) {
                    int n_new = 0;
                    for (size_t i = 0; i < sizeof(snap); i += 3) n_new += snap[i + 2] == 255;
                    assert(n_new > 72 * 16 * 3 / 10 && n_new < 72 * 16 * 7 / 10);
                }
                if (strcmp(tc[k].name, "dip") == 0) {
                    assert(snap[0] <= 8 && snap[2] <= 8);                /* black at the midpoint */
                }
                display_tick(&disp, now + 0.25);
                assert(display_get_raw_rgb(&disp, snap, sizeof(snap)));
                for (size_t i = 0; i < sizeof(snap); i += 3) {
                    assert(snap[i] == 0 && snap[i + 1] == 0 && snap[i + 2] == 255);
                }
            }
        }

        /* Invalid transition rejected with 400 */
        r = do_request(port, "POST", "/draw?transition=spin", "application/json", to_green, strlen(to_green));
        assert(r.status == 400);
        free(r.body);
    }

    /* 6. Built-in pixel icons */
    {
        const char *ic = "[{\"op\":\"clear\"},{\"op\":\"icon\",\"name\":\"pause\",\"x\":4,\"y\":4,\"color\":\"amber\",\"scale\":1}]";
        r = do_request(port, "POST", "/draw", "application/json", ic, strlen(ic));
        assert(r.status == 200);
        free(r.body);
        /* 'pause' row 0 = 0x66 (01100110): x=4+1=5 is lit, x=4+0=4 is black */
        assert(display_get_pixel(&disp, 5, 4, &pr, &pg, &pb) == MARKEE_OK);
        assert(pr == 255 && pg == 191 && pb == 0);
        assert(display_get_pixel(&disp, 4, 4, &pr, &pg, &pb) == MARKEE_OK);
        assert(pr == 0 && pg == 0 && pb == 0);

        const char *bad_ic = "[{\"op\":\"icon\",\"name\":\"unicorn\"}]";
        r = do_request(port, "POST", "/draw", "application/json", bad_ic, strlen(bad_ic));
        assert(r.status == 400);
        free(r.body);
    }

    /* 7. Linear gradients & shape alpha blending */
    {
        const char *gr = "["
            "{\"op\":\"gradient\",\"x\":0,\"y\":0,\"w\":72,\"h\":16,\"from\":\"#000000\",\"to\":\"#ff0000\",\"direction\":\"horizontal\"},"
            "{\"op\":\"rect\",\"x\":0,\"y\":0,\"w\":10,\"h\":10,\"fill\":\"#0000ff\",\"alpha\":0.5}"
            "]";
        r = do_request(port, "POST", "/draw", "application/json", gr, strlen(gr));
        assert(r.status == 200);
        free(r.body);
        /* (71,0) end of gradient -> pure red */
        assert(display_get_pixel(&disp, 71, 0, &pr, &pg, &pb) == MARKEE_OK);
        assert(pr == 255 && pg == 0 && pb == 0);
        /* (0,0) black gradient blended 50% with blue -> (0, 0, ~128) */
        assert(display_get_pixel(&disp, 0, 0, &pr, &pg, &pb) == MARKEE_OK);
        assert(pr == 0 && pg == 0 && pb >= 126 && pb <= 129);

        const char *bad_alpha = "[{\"op\":\"rect\",\"x\":0,\"y\":0,\"w\":4,\"h\":4,\"fill\":\"red\",\"alpha\":1.5}]";
        r = do_request(port, "POST", "/draw", "application/json", bad_alpha, strlen(bad_alpha));
        assert(r.status == 400);
        free(r.body);
    }

    /* 8. CLI helper subcommand & duration parsing */
    {
        assert(cli_is_subcommand("say"));
        assert(cli_is_subcommand("notify"));
        assert(cli_is_subcommand("gif"));
        assert(cli_is_subcommand("timer"));
        assert(cli_is_subcommand("clock"));
        assert(cli_is_subcommand("alert"));
        assert(cli_is_subcommand("clear"));
        assert(cli_is_subcommand("demo"));
        assert(cli_is_subcommand("info"));
        assert(!cli_is_subcommand("--demo"));

        double sec = 0.0;
        assert(cli_parse_duration_sec("90", &sec) && fabs(sec - 90.0) < 0.01);
        assert(cli_parse_duration_sec("25m", &sec) && fabs(sec - 1500.0) < 0.01);
        assert(cli_parse_duration_sec("1h30m15s", &sec) && fabs(sec - 5415.0) < 0.01);
        assert(!cli_parse_duration_sec("0", &sec));
        assert(!cli_parse_duration_sec("abc", &sec));
    }

    /* 9. Optional Bearer token auth (401 without token, 200 with Bearer header or ?token=) */
    {
        server_set_token(srv, "s3cr3t");

        r = do_request(port, "GET", "/info", NULL, NULL, 0);
        assert(r.status == 401);
        free(r.body);

        r = do_request(port, "GET", "/info?token=wrong", NULL, NULL, 0);
        assert(r.status == 401);
        free(r.body);

        r = do_request(port, "GET", "/info?token=s3cr3t", NULL, NULL, 0);
        assert(r.status == 200);
        free(r.body);

        const char *auth_req = "GET /info HTTP/1.1\r\nHost: x\r\nAuthorization: Bearer s3cr3t\r\nConnection: close\r\n\r\n";
        char *raw = raw_exchange(port, auth_req, strlen(auth_req));
        assert(strncmp(raw, "HTTP/1.1 200", 12) == 0);
        free(raw);

        /* CORS OPTIONS preflight remains 204 */
        r = do_request(port, "OPTIONS", "/info", NULL, NULL, 0);
        assert(r.status == 204);
        free(r.body);

        server_set_token(srv, NULL);
    }

    /* 10. Animated GIF recording (/record -> tick 3 distinct colors -> DELETE /record -> decode) */
    {
        r = do_request(port, "POST", "/record?fps=10&max_frames=20", NULL, NULL, 0);
        assert(r.status == 200);
        free(r.body);

        r = do_request(port, "POST", "/fill?color=red", NULL, NULL, 0); free(r.body);
        display_tick(&disp, 30.0);
        r = do_request(port, "POST", "/fill?color=green", NULL, NULL, 0); free(r.body);
        display_tick(&disp, 30.15);
        r = do_request(port, "POST", "/fill?color=blue", NULL, NULL, 0); free(r.body);
        display_tick(&disp, 30.30);

        r = do_request(port, "GET", "/record", NULL, NULL, 0);
        assert(r.status == 200);
        assert(strstr((char *)r.body, "\"frames\":3") != NULL);
        free(r.body);

        r = do_request(port, "DELETE", "/record", NULL, NULL, 0);
        assert(r.status == 200);
        assert(strcmp(r.content_type, "image/gif") == 0);
        assert(gif_has_magic(r.body, r.body_len));

        MarkeeGif *rec = NULL;
        assert(gif_decode(r.body, r.body_len, 72, 16, &rec, NULL, 0));
        assert(rec->frame_count == 3);
        assert(rec->frames[0] == 255 && rec->frames[1] == 0 && rec->frames[2] == 0);
        assert(rec->frames[rec->frame_bytes + 0] == 0 && rec->frames[rec->frame_bytes + 1] == 255);
        assert(rec->frames[2 * rec->frame_bytes + 2] == 255);
        gif_free(rec);
        free(r.body);
    }

    server_stop(srv);
    display_destroy(&disp);
    printf("[PASS] built-in widgets, transitions, icons, gradients, alpha, CLI, token auth & GIF recording\n");
}

static void test_ini_config(void) {
    MarkeeConfig cfg;
    markee_config_defaults(&cfg);
    assert(cfg.width == 72 && cfg.height == 16 && cfg.port == 7433);
    assert(cfg.wake_on_draw == true);

    const char *sample =
        "# markee sample config\n"
        "[markee]\n"
        "resolution = 128x32\n"
        "zoom = 1.5\n"
        "shape = circle\n"
        "monochrome = #ffbf00 ; amber\n"
        "host = 0.0.0.0\n"
        "port = 9090\n"
        "token = \"my-secret-token\"\n"
        "always_on_top = true\n"
        "borderless = yes\n"
        "corner = top-right\n"
        "case = charcoal\n"
        "idle_dim = 120\n"
        "idle_brightness = 15\n"
        "wake_on_draw = false\n"
        "demo = on\n"
        "mute = true\n"
        "save_position = true\n";
    char err[128] = {0};
    assert(markee_config_parse_string(sample, &cfg, err, sizeof(err)));
    assert(cfg.width == 128 && cfg.height == 32);
    assert(fabsf(cfg.zoom - 1.5f) < 0.01f);
    assert(cfg.pixel_shape == MARKEE_PIXEL_CIRCLE);
    assert(cfg.mono_enabled && cfg.mono_color.r == 255 && cfg.mono_color.g == 191 && cfg.mono_color.b == 0);
    assert(strcmp(cfg.host, "0.0.0.0") == 0);
    assert(cfg.port == 9090);
    assert(strcmp(cfg.token, "my-secret-token") == 0);
    assert(cfg.always_on_top && cfg.borderless && cfg.start_demo && cfg.mute && cfg.save_position);
    assert(cfg.corner == MARKEE_CORNER_TOP_RIGHT);
    assert(cfg.case_theme == MARKEE_CASE_CHARCOAL);
    assert(fabs(cfg.idle_dim_sec - 120.0) < 0.01 && cfg.idle_brightness == 15);
    assert(cfg.wake_on_draw == false);
    assert(markee_config_parse_string("wake_on_draw = yes\n", &cfg, err, sizeof(err)));
    assert(cfg.wake_on_draw == true);
    assert(!markee_config_parse_string("wake_on_draw = maybe\n", &cfg, err, sizeof(err)));
    assert(cfg.layer_shell == MARKEE_LAYER_OFF && cfg.tray);
    assert(cfg.dock_icon && !cfg.dock_icon_set && !cfg.all_spaces && !cfg.pin_to_desktop);
    assert(markee_config_parse_string("layer_shell = top\ntray = off\ndock_icon = false\nall_spaces = true\npin_to_desktop = yes\n",
                                      &cfg, err, sizeof(err)));
    assert(cfg.layer_shell == MARKEE_LAYER_TOP && !cfg.tray);
    assert(!cfg.dock_icon && cfg.dock_icon_set && cfg.all_spaces && cfg.pin_to_desktop);
    assert(markee_config_parse_string("dock = true\nsticky = off\ndesktop_widget = false\n", &cfg, err, sizeof(err)));
    assert(cfg.dock_icon && cfg.dock_icon_set && !cfg.all_spaces && !cfg.pin_to_desktop);
    assert(!markee_config_parse_string("dock_icon = nope\n", &cfg, err, sizeof(err)));
    assert(cfg.dock_icon == true);
    assert(!markee_config_parse_string("all_spaces = maybe\n", &cfg, err, sizeof(err)));
    assert(cfg.all_spaces == false);
    assert(!markee_config_parse_string("pin_to_desktop = sideways\n", &cfg, err, sizeof(err)));
    assert(cfg.pin_to_desktop == false);
    assert(!cfg.hide_from_capture && !cfg.click_through && cfg.snap_to_edges &&
           !cfg.global_hotkeys && cfg.dark_mode_brightness == 0);
    assert(markee_config_parse_string(
        "hide_from_capture = true\nclick_through = yes\nsnap_to_edges = false\n"
        "global_hotkeys = on\ndark_mode_brightness = 45\n", &cfg, err, sizeof(err)));
    assert(cfg.hide_from_capture && cfg.click_through && !cfg.snap_to_edges &&
           cfg.global_hotkeys && cfg.dark_mode_brightness == 45);
    assert(markee_config_parse_string(
        "privacy = off\nghost = false\nsnap = true\nhotkeys = off\ndark_brightness = 0\n",
        &cfg, err, sizeof(err)));
    assert(!cfg.hide_from_capture && !cfg.click_through && cfg.snap_to_edges &&
           !cfg.global_hotkeys && cfg.dark_mode_brightness == 0);
    assert(!markee_config_parse_string("dark_mode_brightness = 150\n", &cfg, err, sizeof(err)));
    assert(cfg.dark_mode_brightness == 0);
    assert(cfg.live_dock_icon == true);
    assert(markee_config_parse_string("live_dock_icon = false\n", &cfg, err, sizeof(err)));
    assert(!cfg.live_dock_icon);
    assert(markee_config_parse_string("dock_preview = on\n", &cfg, err, sizeof(err)));
    assert(cfg.live_dock_icon);
    assert(!markee_config_parse_string("live_dock_icon = maybe\n", &cfg, err, sizeof(err)));
    assert(cfg.live_dock_icon == true);
    assert(markee_config_parse_string("case = auto\nmonochrome = accent\n", &cfg, err, sizeof(err)));
    assert(cfg.case_theme == MARKEE_CASE_AUTO && cfg.mono_enabled && cfg.mono_accent);
    assert(markee_config_parse_string("monochrome = amber\n", &cfg, err, sizeof(err)));
    assert(cfg.mono_enabled && !cfg.mono_accent);
    assert(markee_config_parse_string("monochrome = off\n", &cfg, err, sizeof(err)));
    assert(!cfg.mono_enabled && !cfg.mono_accent);
#ifdef __APPLE__
    assert(markee_keychain_supported());
#else
    assert(!markee_keychain_supported());
#endif
    /* Sleep/wake idle-dim touch helper and VoiceOver accessible text tracking */
    MarkeeDisplay wake_disp;
    assert(display_init(&wake_disp, 72, 16, false));
    char a11y[256] = {0};
    assert(display_get_accessible_text(&wake_disp, a11y, sizeof(a11y)));
    assert(strcmp(a11y, "Blank") == 0);
    const char *a11y_ops = "[{\"op\":\"clear\"},{\"op\":\"text\",\"y\":1,\"text\":\"CI\",\"font\":\"3x5\"},"
                           "{\"op\":\"text\",\"y\":8,\"text\":\"Build passed\",\"font\":\"6x8\"}]";
    assert(draw_exec_json_ex(&wake_disp, a11y_ops, strlen(a11y_ops), 0.0, 0.0, NULL, NULL, 0));
    assert(display_get_accessible_text(&wake_disp, a11y, sizeof(a11y)));
    assert(strcmp(a11y, "CI — Build passed") == 0);
    /* Transient notify updates accessible text and restores original on dismiss */
    const char *notif_ops = "[{\"op\":\"clear\"},{\"op\":\"text\",\"y\":4,\"text\":\"Alert!\"}]";
    assert(draw_exec_json_ex(&wake_disp, notif_ops, strlen(notif_ops), 5.0, 0.0, NULL, NULL, 0));
    assert(display_get_accessible_text(&wake_disp, a11y, sizeof(a11y)));
    assert(strcmp(a11y, "Alert!") == 0);
    assert(display_notify_dismiss(&wake_disp));
    assert(display_get_accessible_text(&wake_disp, a11y, sizeof(a11y)));
    assert(strcmp(a11y, "CI — Build passed") == 0);
    display_clear(&wake_disp, true);
    assert(display_get_accessible_text(&wake_disp, a11y, sizeof(a11y)));
    assert(strcmp(a11y, "Blank") == 0);

    display_set_idle_dim(&wake_disp, 10.0, 20);
    display_tick(&wake_disp, 1.0);
    display_tick(&wake_disp, 20.0);
    bool dimmed = false;
    display_get_idle_dim(&wake_disp, NULL, NULL, &dimmed);
    assert(dimmed);
    display_touch_activity(&wake_disp);
    display_get_idle_dim(&wake_disp, NULL, NULL, &dimmed);
    assert(!dimmed);
    display_destroy(&wake_disp);
    assert(markee_config_parse_string("layer = background\n", &cfg, err, sizeof(err)));
    assert(cfg.layer_shell == MARKEE_LAYER_BACKGROUND);
    assert(!markee_config_parse_string("layer_shell = sideways\n", &cfg, err, sizeof(err)));
    assert(cfg.layer_shell == MARKEE_LAYER_OFF);

    /* Compass and mixed position values in INI config */
    MarkeeConfig pcfg;
    markee_config_defaults(&pcfg);
    assert(markee_config_parse_string("position = SE\n", &pcfg, err, sizeof(err)));
    assert(!pcfg.has_position && pcfg.corner == MARKEE_CORNER_BOTTOM_RIGHT);
    assert(markee_config_parse_string("position = center,90\n", &pcfg, err, sizeof(err)));
    assert(pcfg.has_position && pcfg.center_x && !pcfg.center_y && pcfg.pos_y == 90);

    /* Reject unknown key and bad value, while continuing to parse the rest of the file */
    MarkeeConfig bad;
    markee_config_defaults(&bad);
    assert(!markee_config_parse_string("bogus_key = 1\n", &bad, err, sizeof(err)));
    assert(!markee_config_parse_string("port = 99999\n", &bad, err, sizeof(err)));

    /* Misconfigured property resets to default and does not skip subsequent keys */
    MarkeeConfig partial;
    markee_config_defaults(&partial);
    char perr[256] = {0};
    const char *mixed =
        "resolution = 128x32\n"
        "case = retro\n"
        "case = graphite\n"
        "port = 99999\n"
        "zoom = 2.0\n"
        "shape = circle\n";
    assert(!markee_config_parse_string(mixed, &partial, perr, sizeof(perr)));
    assert(partial.width == 128 && partial.height == 32);
    assert(partial.case_theme == MARKEE_CASE_WHITE); /* reset to default */
    assert(partial.port == MARKEE_DEFAULT_PORT);     /* reset to default */
    assert(fabsf(partial.zoom - 2.0f) < 0.01f);      /* parsed after errors */
    assert(partial.pixel_shape == MARKEE_PIXEL_CIRCLE);
    assert(strstr(perr, "graphite") != NULL);
    assert(strstr(perr, "99999") != NULL);

    /* Save position round-trip preserving existing keys */
    const char *tmp_path = "/tmp/markee_test_config.ini";
    FILE *fp = fopen(tmp_path, "wb");
    assert(fp != NULL);
    fprintf(fp, "# keep comment\nzoom = 2.0\nposition = 10,20\ncase = retro\n");
    fclose(fp);

    assert(markee_config_save_position(tmp_path, 345, 678));

    MarkeeConfig loaded;
    markee_config_defaults(&loaded);
    assert(markee_config_load_file(tmp_path, &loaded, NULL, err, sizeof(err)));
    assert(fabsf(loaded.zoom - 2.0f) < 0.01f);
    assert(loaded.case_theme == MARKEE_CASE_RETRO);
    assert(loaded.has_position && loaded.pos_x == 345 && loaded.pos_y == 678);

    /* set_key: alias replaced in place, insert at end of section, new section, removal, invalid refused */
    fp = fopen(tmp_path, "wb");
    assert(fp != NULL);
    fprintf(fp, "[display]\n# comment\nzoom = 2.0\n\n[window]\ntopmost = false\nposition = 1,2\n");
    fclose(fp);
    const char *drop_position[] = {"position", NULL};
    assert(markee_config_set_key(tmp_path, "window", "always_on_top", "true", NULL, NULL, 0));
    assert(markee_config_set_key(tmp_path, "display", "shape", "circle", NULL, NULL, 0));
    assert(markee_config_set_key(tmp_path, "window", "corner", "top-left", drop_position, NULL, 0));
    assert(markee_config_set_key(tmp_path, "server", "token", "a#b c", NULL, NULL, 0));
    assert(markee_config_set_key(tmp_path, "display", "zoom", NULL, NULL, NULL, 0));
    char serr[256] = {0};
    assert(!markee_config_set_key(tmp_path, "server", "port", "99999", NULL, serr, sizeof(serr)));
    assert(strstr(serr, "99999") != NULL);
    assert(!markee_config_set_key(tmp_path, "server", "label", "a\nb", NULL, NULL, 0));
    assert(!markee_config_set_key(tmp_path, "server", "token", "a\"b';c", NULL, serr, sizeof(serr)));
    assert(strstr(serr, "quote") != NULL);
    char got[512] = {0};
    fp = fopen(tmp_path, "rb");
    assert(fp != NULL);
    size_t got_len = fread(got, 1, sizeof(got) - 1, fp);
    fclose(fp);
    got[got_len] = '\0';
    assert(strcmp(got, "[display]\n# comment\nshape = circle\n\n[window]\nalways_on_top = true\n"
                       "corner = top-left\n\n[server]\ntoken = \"a#b c\"\n") == 0);
    markee_config_defaults(&loaded);
    assert(markee_config_load_file(tmp_path, &loaded, NULL, err, sizeof(err)));
    assert(loaded.always_on_top && loaded.pixel_shape == MARKEE_PIXEL_CIRCLE && !loaded.has_position);
    assert(loaded.corner == MARKEE_CORNER_TOP_LEFT && strcmp(loaded.token, "a#b c") == 0);

    /* Alias key and alias remove_keys canonicalize without duplicating keys */
    fp = fopen(tmp_path, "wb");
    assert(fp != NULL);
    fprintf(fp, "[window]\ntopmost = false\npos = 1,2\n");
    fclose(fp);
    const char *drop_pos_alias[] = {"pos", NULL};
    assert(markee_config_set_key(tmp_path, "window", "topmost", "true", drop_pos_alias, NULL, 0));
    fp = fopen(tmp_path, "rb");
    assert(fp != NULL);
    got_len = fread(got, 1, sizeof(got) - 1, fp);
    fclose(fp);
    got[got_len] = '\0';
    assert(strcmp(got, "[window]\nalways_on_top = true\n") == 0);

    /* save_position drops corner even when position precedes corner in the file */
    fp = fopen(tmp_path, "wb");
    assert(fp != NULL);
    fprintf(fp, "position = 10,20\n[window]\ncorner = top-right\n");
    fclose(fp);
    assert(markee_config_save_position(tmp_path, 345, 678));
    markee_config_defaults(&loaded);
    assert(markee_config_load_file(tmp_path, &loaded, NULL, err, sizeof(err)));
    assert(loaded.has_position && loaded.pos_x == 345 && loaded.pos_y == 678);
    remove(tmp_path);

    printf("[PASS] INI config file parsing and window position persistence\n");
}

/* Write text to a fresh temp file; returns its path in out (size >= 64). */
static void write_temp(char *out, const char *text) {
    snprintf(out, 64, "/tmp/markee_cli_XXXXXX");
    int fd = mkstemp(out);
    assert(fd >= 0);
    size_t len = strlen(text);
    assert(write(fd, text, len) == (ssize_t)len);
    close(fd);
}

static int run_cli(const char *const *args, int n) {
    char *argv[16];
    assert(n < 16);
    for (int i = 0; i < n; i++) argv[i] = (char *)args[i];
    argv[n] = NULL;
    return cli_run(n, argv);
}

static void test_cli_client(void) {
    MarkeeDisplay disp;
    assert(display_init(&disp, 72, 16, false));
    MarkeeServer *srv = server_start(&disp, "127.0.0.1", 0);
    assert(srv != NULL);
    uint16_t port = server_get_port(srv);
    server_set_token(srv, "cl1t0k");
    char port_s[8];
    snprintf(port_s, sizeof(port_s), "%u", (unsigned)port);

    unsetenv("MARKEE_HOST");
    unsetenv("MARKEE_PORT");
    unsetenv("MARKEE_TOKEN");

    assert(cli_is_subcommand("draw"));

    /* Port and token come from config.ini; a wildcard host maps to loopback. */
    char cfg_text[128], cfg_path[64];
    snprintf(cfg_text, sizeof(cfg_text), "host = 0.0.0.0\nport = %u\ntoken = cl1t0k\n", (unsigned)port);
    write_temp(cfg_path, cfg_text);

    uint8_t pr, pg, pb;
    const char *red[] = {"markee", "draw", "[{\"op\":\"clear\",\"color\":\"red\"}]", "--config", cfg_path};
    assert(run_cli(red, 5) == 0);
    assert(display_get_pixel(&disp, 0, 0, &pr, &pg, &pb) == MARKEE_OK);
    assert(pr == 255 && pg == 0 && pb == 0);

    /* Ops read from a file, with a transition. */
    char ops_path[64];
    write_temp(ops_path, "[{\"op\":\"clear\",\"color\":\"#0000ff\"}]");
    const char *blue[] = {"markee", "draw", ops_path, "--config", cfg_path};
    assert(run_cli(blue, 5) == 0);
    assert(display_get_pixel(&disp, 0, 0, &pr, &pg, &pb) == MARKEE_OK);
    assert(pr == 0 && pg == 0 && pb == 255);

    /* --transition-ms reaches the server: 1000 ms fade, 500 ms in -> about half blended. */
    display_tick(&disp, 100.0);
    const char *slow[] = {"markee", "draw", "[{\"op\":\"clear\",\"color\":\"red\"}]", "--config", cfg_path,
                          "--transition", "fade", "--transition-ms", "1000"};
    assert(run_cli(slow, 9) == 0);
    display_tick(&disp, 100.5);
    uint8_t tsnap[MARKEE_FRAME_BYTES];
    assert(display_get_raw_rgb(&disp, tsnap, sizeof(tsnap)));
    assert(tsnap[0] >= 120 && tsnap[0] <= 136 && tsnap[2] >= 120 && tsnap[2] <= 136);
    display_tick(&disp, 101.1);
    assert(display_get_raw_rgb(&disp, tsnap, sizeof(tsnap)));
    assert(tsnap[0] == 255 && tsnap[2] == 0);
    /* Out of range, non-numeric, or without --transition: rejected locally. */
    const char *ms_low[] = {"markee", "draw", "[]", "--config", cfg_path, "--transition", "fade", "--transition-ms", "10"};
    assert(run_cli(ms_low, 9) != 0);
    const char *ms_nan[] = {"markee", "say", "hi", "--config", cfg_path, "--transition", "fade", "--transition-ms", "slow"};
    assert(run_cli(ms_nan, 9) != 0);
    const char *ms_alone[] = {"markee", "say", "hi", "--config", cfg_path, "--transition-ms", "500"};
    assert(run_cli(ms_alone, 7) != 0);
    const char *say_ms[] = {"markee", "say", "hi", "--config", cfg_path, "--transition", "dip", "--transition-ms", "400"};
    assert(run_cli(say_ms, 9) == 0);
    display_tick(&disp, 102.0);
    const char *blue2[] = {"markee", "draw", ops_path, "--config", cfg_path};
    assert(run_cli(blue2, 5) == 0);

    /* Env overrides config (bad port fails); a flag overrides env. */
    setenv("MARKEE_PORT", "1", 1);
    assert(run_cli(red, 5) != 0);
    const char *flag[] = {"markee", "draw", "[{\"op\":\"clear\",\"color\":\"lime\"}]", "--config", cfg_path, "-p", port_s};
    assert(run_cli(flag, 7) == 0);
    assert(display_get_pixel(&disp, 0, 0, &pr, &pg, &pb) == MARKEE_OK);
    assert(pr == 0 && pg == 255 && pb == 0);
    unsetenv("MARKEE_PORT");

    /* --no-config drops the config token -> 401 -> non-zero exit. */
    const char *nocfg[] = {"markee", "info", "--no-config", "-p", port_s};
    assert(run_cli(nocfg, 5) != 0);

    /* Invalid ops are rejected by the server; missing files and bad --config fail locally. */
    const char *bad[] = {"markee", "draw", "[{\"op\":\"nope\"}]", "--config", cfg_path};
    assert(run_cli(bad, 5) != 0);
    const char *missing[] = {"markee", "draw", "/nonexistent/ops.json", "--config", cfg_path};
    assert(run_cli(missing, 5) != 0);
    const char *badcfg[] = {"markee", "info", "--config", "/nonexistent/markee.ini"};
    assert(run_cli(badcfg, 4) != 0);

    unlink(cfg_path);
    unlink(ops_path);
    server_stop(srv);
    display_destroy(&disp);
    printf("[PASS] CLI client (markee draw, --transition-ms, config.ini host/port/token, env + flag precedence)\n");
}

typedef struct {
    MarkeeDisplay *disp;
    atomic_bool running;
} TickerArg;

static void *ticker_thread_main(void *arg) {
    TickerArg *ta = (TickerArg *)arg;
    double t = 0.0;
    struct timespec ts = {.tv_sec = 0, .tv_nsec = 2000000L}; /* 2 ms */
    while (atomic_load(&ta->running)) {
        display_tick(ta->disp, t);
        t += 0.05;
        nanosleep(&ts, NULL);
    }
    return NULL;
}

/* Like the main loop: ticks with real time, which --fake-time replaces with the fake clock. */
static void *fake_clock_loop_main(void *arg) {
    TickerArg *ta = (TickerArg *)arg;
    double real = 1000.0;
    struct timespec ts = {.tv_sec = 0, .tv_nsec = 2000000L}; /* 2 ms */
    while (atomic_load(&ta->running)) {
        display_tick(ta->disp, display_clock(ta->disp, real));
        real += 0.05;
        nanosleep(&ts, NULL);
    }
    return NULL;
}

static void test_debug_tick_api(void) {
    MarkeeDisplay disp;
    assert(display_init(&disp, 72, 16, false));
    MarkeeAudio *audio = audio_create(false);
    assert(audio != NULL);
    MarkeeServer *srv = server_start_ex(&disp, audio, "127.0.0.1", 0, NULL);
    assert(srv != NULL);
    uint16_t port = server_get_port(srv);

    /* Without --fake-time: 409, and /info reports null. */
    HttpResp r = do_request(port, "POST", "/debug/tick?ms=10", NULL, NULL, 0);
    assert(r.status == 409);
    free(r.body);
    r = do_request(port, "GET", "/info", NULL, NULL, 0);
    assert(r.status == 200 && strstr((char *)r.body, "\"fake_time_ms\":null") != NULL);
    free(r.body);
    assert(display_clock(&disp, 7.5) == 7.5);

    display_set_fake_time(&disp, true);
    assert(display_clock(&disp, 7.5) == 0.0);
    TickerArg ta = {.disp = &disp};
    atomic_store(&ta.running, true);
    pthread_t th;
    assert(pthread_create(&th, NULL, fake_clock_loop_main, &ta) == 0);

    /* Bad input: 400; wrong method: 405. */
    const char *bad[] = {"/debug/tick", "/debug/tick?ms=", "/debug/tick?ms=-1",
                         "/debug/tick?ms=3600001", "/debug/tick?ms=abc", "/debug/tick?ms=1.5"};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        r = do_request(port, "POST", bad[i], NULL, NULL, 0);
        assert(r.status == 400);
        free(r.body);
    }
    r = do_request(port, "GET", "/debug/tick?ms=1", NULL, NULL, 0);
    assert(r.status == 405);
    free(r.body);

    /* A 1 s notification lasts exactly 1 s of fake time, however long real time runs. */
    r = do_request(port, "POST", "/fill?color=blue", NULL, NULL, 0);
    assert(r.status == 200);
    free(r.body);
    const char *notif = "{\"text\":\"T\",\"ttl\":1}";
    r = do_request(port, "POST", "/notify", "application/json", notif, strlen(notif));
    assert(r.status == 200);
    free(r.body);
    struct timespec pause = {.tv_sec = 0, .tv_nsec = 50000000L}; /* 50 ms real, ~25 loop ticks */
    nanosleep(&pause, NULL);
    r = do_request(port, "POST", "/debug/tick?ms=900", NULL, NULL, 0);
    assert(r.status == 200);
    assert(strstr((char *)r.body, "\"now_ms\":900") != NULL);
    assert(strstr((char *)r.body, "\"ticked\":true") != NULL);
    free(r.body);
    r = do_request(port, "GET", "/notify", NULL, NULL, 0);
    assert(strstr((char *)r.body, "\"active\":true") != NULL);
    free(r.body);
    r = do_request(port, "POST", "/api/debug/tick?ms=200", NULL, NULL, 0);
    assert(r.status == 200 && strstr((char *)r.body, "\"now_ms\":1100") != NULL);
    free(r.body);
    r = do_request(port, "GET", "/notify", NULL, NULL, 0);
    assert(strstr((char *)r.body, "\"active\":false") != NULL);
    free(r.body);
    r = do_request(port, "GET", "/info", NULL, NULL, 0);
    assert(strstr((char *)r.body, "\"fake_time_ms\":1100") != NULL);
    free(r.body);
    double wall0 = display_wall_clock(&disp);
    r = do_request(port, "POST", "/debug/tick?ms=0", NULL, NULL, 0);
    assert(r.status == 200);
    free(r.body);
    assert(display_wall_clock(&disp) == wall0);

    atomic_store(&ta.running, false);
    pthread_join(th, NULL);
    server_stop(srv);
    audio_destroy(audio);
    display_destroy(&disp);
    printf("[PASS] fake clock (--fake-time, POST /debug/tick)\n");
}

static void test_concurrency_and_security_regressions(void) {
    MarkeeDisplay disp;
    assert(display_init(&disp, 72, 16, false));

    /* 1. Startup auth token is active immediately on server_start_ex() */
    {
        MarkeeServer *auth_srv = server_start_ex(&disp, NULL, "127.0.0.1", 0, "boot-secret");
        assert(auth_srv != NULL);
        uint16_t aport = server_get_port(auth_srv);
        HttpResp r = do_request(aport, "GET", "/info", NULL, NULL, 0);
        assert(r.status == 401);
        free(r.body);
        r = do_request(aport, "GET", "/info?token=boot-secret", NULL, NULL, 0);
        assert(r.status == 200);
        free(r.body);
        server_stop(auth_srv);
    }

    MarkeeServer *srv = server_start(&disp, "127.0.0.1", 0);
    assert(srv != NULL);
    uint16_t port = server_get_port(srv);
    uint8_t pr = 0, pg = 0, pb = 0;

    /* 2. Chunked transfer: valid multi-chunk succeeds, overflow chunk header -> 400 */
    {
        const char *good =
            "POST /draw HTTP/1.1\r\n"
            "Host: 127.0.0.1\r\n"
            "Transfer-Encoding: chunked\r\n"
            "Connection: close\r\n\r\n"
            "10\r\n[{\"op\":\"clear\",\"\r\n"
            "10\r\ncolor\":\"#112233\"\r\n"
            "2\r\n}]\r\n"
            "0\r\n\r\n";
        char *resp = raw_exchange(port, good, strlen(good));
        assert(strncmp(resp, "HTTP/1.1 200", 12) == 0);
        free(resp);
        assert(display_get_pixel(&disp, 0, 0, &pr, &pg, &pb) == MARKEE_OK);
        assert(pr == 0x11 && pg == 0x22 && pb == 0x33);

        const char *overflow =
            "POST /draw HTTP/1.1\r\n"
            "Host: 127.0.0.1\r\n"
            "Transfer-Encoding: chunked\r\n"
            "Connection: close\r\n\r\n"
            "1\r\n[\r\n"
            "ffffffffffffffff\r\n"
            "AAAA\r\n";
        resp = raw_exchange(port, overflow, strlen(overflow));
        assert(strncmp(resp, "HTTP/1.1 400", 12) == 0);
        free(resp);
    }

    /* 3. Huge draw coordinates do not hang or overflow signed ints */
    {
        const char *huge =
            "[{\"op\":\"clear\"},"
            "{\"op\":\"line\",\"x1\":-2000000000,\"y1\":8,\"x2\":2000000000,\"y2\":8,\"color\":\"red\"},"
            "{\"op\":\"rect\",\"x\":2147483640,\"y\":0,\"w\":20,\"h\":20,\"fill\":\"blue\"}]";
        HttpResp r = do_request(port, "POST", "/draw", "application/json", huge, strlen(huge));
        assert(r.status == 200);
        free(r.body);
        assert(display_get_pixel(&disp, 36, 8, &pr, &pg, &pb) == MARKEE_OK);
        assert(pr == 255 && pg == 0 && pb == 0);
    }

    /* 4. NaN query parameters are rejected with 400 */
    {
        const char *clear_op = "[{\"op\":\"clear\"}]";
        HttpResp r = do_request(port, "POST", "/draw?ttl=nan", "application/json",
                                clear_op, strlen(clear_op));
        assert(r.status == 400);
        free(r.body);
        r = do_request(port, "POST", "/idle?timeout=nan", NULL, NULL, 0);
        assert(r.status == 400);
        free(r.body);
        const char *tiny_gif = "GIF89a";
        r = do_request(port, "POST", "/animate?speed=nan", "image/gif", tiny_gif, 6);
        assert(r.status == 400);
        free(r.body);
    }

    /* 5. Direct writes cancel any active transition immediately */
    {
        HttpResp r = do_request(port, "POST", "/fill?color=red", NULL, NULL, 0);
        assert(r.status == 200);
        free(r.body);
        display_tick(&disp, 1.0);
        const char *to_blue = "[{\"op\":\"clear\",\"color\":\"blue\"}]";
        r = do_request(port, "POST", "/draw?transition=fade&transition_ms=5000",
                       "application/json", to_blue, strlen(to_blue));
        assert(r.status == 200);
        free(r.body);
        r = do_request(port, "POST", "/fill?color=green", NULL, NULL, 0);
        assert(r.status == 200);
        free(r.body);
        display_tick(&disp, 1.5);
        uint8_t snap[MARKEE_FRAME_BYTES];
        assert(display_get_raw_rgb(&disp, snap, sizeof(snap)));
        assert(snap[0] == 0 && snap[1] == 255 && snap[2] == 0);
    }

    /* 6. Concurrent monochrome recording + 60 Hz ticking has no UAF/race */
    {
        display_set_monochrome(&disp, true, 255, 191, 0);
        TickerArg ta = {.disp = &disp, .running = true};
        pthread_t th;
        assert(pthread_create(&th, NULL, ticker_thread_main, &ta) == 0);

        for (int i = 0; i < 15; i++) {
            HttpResp r = do_request(port, "POST", "/record?fps=30&max_frames=30", NULL, NULL, 0);
            assert(r.status == 200);
            free(r.body);
            struct timespec nap = {.tv_sec = 0, .tv_nsec = 8000000L};
            nanosleep(&nap, NULL);
            r = do_request(port, "DELETE", "/record", NULL, NULL, 0);
            assert(r.status == 200 || r.status == 400);
            free(r.body);
        }

        atomic_store(&ta.running, false);
        pthread_join(th, NULL);
        display_set_monochrome(&disp, false, 0, 0, 0);
    }

    /* 7. server_stop() safely drains active Keep-Alive and SSE connections */
    {
        int ka_fd = connect_local(port);
        HttpResp r = do_request_on_fd(ka_fd, "GET", "/info", NULL, NULL, 0, true);
        assert(r.status == 200);
        free(r.body);

        int sse_fd = connect_local(port);
        const char *sse = "GET /events?stream=1 HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n";
        send_all(sse_fd, sse, strlen(sse));
        char tmp[128];
        assert(recv(sse_fd, tmp, sizeof(tmp), 0) > 0);

        server_stop(srv);
        close(ka_fd);
        close(sse_fd);
    }

    display_destroy(&disp);
    printf("[PASS] security & concurrency regressions (chunked overflow, auth startup, draw clipping, NaN, transition cancel, mono record race, shutdown drain)\n");
}

typedef struct {
    uint16_t port;
    MarkeeDisplay *disp;
    int x;
    atomic_bool failed;
} DrawRaceArg;

/* Repeatedly draw one pixel and check that no concurrent /draw wiped it. */
static void *draw_race_thread_main(void *arg) {
    DrawRaceArg *a = (DrawRaceArg *)arg;
    for (int i = 1; i <= 150; i++) {
        char body[128];
        snprintf(body, sizeof(body),
                 "[{\"op\":\"pixel\",\"x\":%d,\"y\":0,\"color\":\"#%02x0000\"}]", a->x, i);
        HttpResp r = do_request(a->port, "POST", "/draw", "application/json", body, strlen(body));
        free(r.body);
        uint8_t pr = 0, pg = 0, pb = 0;
        display_get_pixel(a->disp, a->x, 0, &pr, &pg, &pb);
        if (r.status != 200 || pr != (uint8_t)i) atomic_store(&a->failed, true);
    }
    return NULL;
}

static void test_audit2_fixes(void) {
    MarkeeDisplay disp;
    assert(display_init(&disp, 72, 16, false));
    MarkeeServer *srv = server_start(&disp, "127.0.0.1", 0);
    assert(srv != NULL);
    uint16_t port = server_get_port(srv);

    /* 1. Concurrent /draw batches never drop each other's pixels */
    {
        DrawRaceArg a = {.port = port, .disp = &disp, .x = 0, .failed = false};
        DrawRaceArg b = {.port = port, .disp = &disp, .x = 1, .failed = false};
        pthread_t ta, tb;
        assert(pthread_create(&ta, NULL, draw_race_thread_main, &a) == 0);
        assert(pthread_create(&tb, NULL, draw_race_thread_main, &b) == 0);
        pthread_join(ta, NULL);
        pthread_join(tb, NULL);
        assert(!atomic_load(&a.failed) && !atomic_load(&b.failed));
    }

    /* 2. Without a token, browser requests from foreign origins are refused */
    {
        struct { const char *origin; const char *host; int status; } cases[] = {
            {"http://evil.example", "127.0.0.1", 403},
            {"null", "127.0.0.1", 403},
            {"http://localhost.evil.example", "127.0.0.1", 403},
            {"http://localhost:3000", "127.0.0.1", 200},
            {"http://127.0.0.1", "127.0.0.1", 200},
            {"http://[::1]:9", "127.0.0.1", 200},
            {"http://192.168.1.5:8080", "192.168.1.5:8080", 200}, /* /ui served over LAN */
        };
        for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
            char req[512];
            snprintf(req, sizeof(req),
                     "GET /info HTTP/1.1\r\nHost: %s\r\nOrigin: %s\r\nConnection: close\r\n\r\n",
                     cases[i].host, cases[i].origin);
            char *resp = raw_exchange(port, req, strlen(req));
            char want[16];
            snprintf(want, sizeof(want), "HTTP/1.1 %d", cases[i].status);
            assert(strncmp(resp, want, strlen(want)) == 0);
            free(resp);
        }
        /* With a token, the token decides, whatever the origin */
        MarkeeServer *tsrv = server_start_ex(&disp, NULL, "127.0.0.1", 0, "s3cret");
        assert(tsrv != NULL);
        const char *treq = "GET /info?token=s3cret HTTP/1.1\r\nHost: x\r\nOrigin: http://evil.example\r\n"
                           "Connection: close\r\n\r\n";
        char *resp = raw_exchange(server_get_port(tsrv), treq, strlen(treq));
        assert(strncmp(resp, "HTTP/1.1 200", 12) == 0);
        free(resp);
        server_stop(tsrv);
    }

    /* 3. /events?stream=0 returns JSON and keeps the connection alive */
    {
        int fd = connect_local(port);
        HttpResp r = do_request_on_fd(fd, "GET", "/events?stream=0", NULL, NULL, 0, true);
        assert(r.status == 200);
        free(r.body);
        r = do_request_on_fd(fd, "GET", "/info", NULL, NULL, 0, true);
        assert(r.status == 200);
        free(r.body);
        close(fd);
    }

    /* 4. Integer query parameters outside int range are rejected, not wrapped */
    {
        const char *bad[] = {"/pixel?x=4294967296&y=0", "/pixel?x=0&y=-4294967296",
                             "/pixel?x=99999999999999999999&y=0"};
        for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
            HttpResp r = do_request(port, "GET", bad[i], NULL, NULL, 0);
            assert(r.status == 400);
            assert(strstr((const char *)r.body, "integer") != NULL);
            free(r.body);
        }
    }

    /* 5. Invalid scroll speeds are errors (not silently replaced); huge x still scrolls safely */
    {
        const char *bad[] = {
            "[{\"op\":\"text\",\"text\":\"hi\",\"scroll\":true,\"speed\":1e12}]",
            "[{\"op\":\"text\",\"text\":\"hi\",\"scroll\":true,\"speed\":0}]",
            "[{\"op\":\"text\",\"text\":\"hi\",\"scroll\":true,\"speed\":-5}]",
            "[{\"op\":\"text\",\"text\":\"hi\",\"scroll\":true,\"speed\":\"fast\"}]",
        };
        for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
            HttpResp r = do_request(port, "POST", "/draw", "application/json", bad[i], strlen(bad[i]));
            assert(r.status == 400);
            assert(strstr((const char *)r.body, "speed") != NULL);
            free(r.body);
        }
        const char *nbad = "{\"text\":\"hi\",\"speed\":5000}";
        HttpResp r = do_request(port, "POST", "/notify", "application/json", nbad, strlen(nbad));
        assert(r.status == 400);
        free(r.body);

        const char *edge =
            "[{\"op\":\"text\",\"x\":2147483647,\"text\":\"hi\",\"scroll\":true,\"speed\":1000,"
            "\"clip\":[-2147483647,0,2147483647,16]}]";
        r = do_request(port, "POST", "/draw", "application/json", edge, strlen(edge));
        assert(r.status == 200);
        free(r.body);
        for (double t = 0.0; t < 3.0e6; t += 7.3e5) display_tick(&disp, t); /* weeks of scrolling */
        r = do_request(port, "POST", "/fill?color=black", NULL, NULL, 0);
        free(r.body);
    }

    /* 6. Over-long scroll / notify text is an error, not silently truncated */
    {
        char body[1200];
        char text[600];
        memset(text, 'A', 512);
        text[512] = '\0';
        snprintf(body, sizeof(body), "[{\"op\":\"text\",\"text\":\"%s\",\"scroll\":true}]", text);
        HttpResp r = do_request(port, "POST", "/draw", "application/json", body, strlen(body));
        assert(r.status == 400);
        free(r.body);
        text[511] = '\0'; /* the longest allowed */
        snprintf(body, sizeof(body), "[{\"op\":\"text\",\"text\":\"%s\",\"scroll\":true}]", text);
        r = do_request(port, "POST", "/draw", "application/json", body, strlen(body));
        assert(r.status == 200);
        free(r.body);

        text[256] = '\0';
        snprintf(body, sizeof(body), "{\"text\":\"%s\"}", text);
        r = do_request(port, "POST", "/notify", "application/json", body, strlen(body));
        assert(r.status == 400);
        free(r.body);
        r = do_request(port, "POST", "/notify", "text/plain", text, strlen(text));
        assert(r.status == 400);
        free(r.body);
        /* 255 control chars: worst-case escaping still fits the internal batch */
        char ctl[256];
        memset(ctl, '\x01', 255);
        ctl[255] = '\0';
        r = do_request(port, "POST", "/notify", "text/plain", ctl, strlen(ctl));
        assert(r.status == 200);
        free(r.body);
        r = do_request(port, "DELETE", "/notify", NULL, NULL, 0);
        free(r.body);
    }

    /* 7. Bodies over 1 MiB are refused before being read */
    {
        char req[256];
        snprintf(req, sizeof(req),
                 "POST /frame HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Length: %d\r\n"
                 "Connection: close\r\n\r\n", MARKEE_MAX_BODY_BYTES + 1);
        char *resp = raw_exchange(port, req, strlen(req));
        assert(strncmp(resp, "HTTP/1.1 413", 12) == 0);
        free(resp);
        assert(MARKEE_MAX_BODY_BYTES == 1024 * 1024);
    }


    /* 8. "scroll": N scrolls N passes, then rests left-aligned as static text */
    {
        const char *bad[] = {"1.5", "-1", "1001", "\"yes\""};
        for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
            char body[160];
            snprintf(body, sizeof(body), "[{\"op\":\"text\",\"text\":\"AB\",\"scroll\":%s}]", bad[i]);
            HttpResp r = do_request(port, "POST", "/draw", "application/json", body, strlen(body));
            assert(r.status == 400);
            free(r.body);
        }

        static uint8_t moving[MARKEE_FRAME_BYTES], done[MARKEE_FRAME_BYTES], later[MARKEE_FRAME_BYTES],
            still[MARKEE_FRAME_BYTES];
        /* 6x8 "AB" is 12 px wide: one pass = 72 + 12 = 84 px = 0.84 s at 100 px/s */
        const char *once = "[{\"op\":\"clear\"},{\"op\":\"text\",\"x\":0,\"y\":4,\"text\":\"AB\","
                           "\"scroll\":1,\"speed\":100}]";
        HttpResp r = do_request(port, "POST", "/draw", "application/json", once, strlen(once));
        assert(r.status == 200);
        free(r.body);
        display_tick(&disp, 100.0);
        display_tick(&disp, 100.5);
        assert(display_get_raw_rgb(&disp, moving, sizeof(moving)));
        display_tick(&disp, 100.9);
        assert(display_get_raw_rgb(&disp, done, sizeof(done)));
        display_tick(&disp, 130.0);
        assert(display_get_raw_rgb(&disp, later, sizeof(later)));

        const char *fixed = "[{\"op\":\"clear\"},{\"op\":\"text\",\"x\":0,\"y\":4,\"text\":\"AB\"}]";
        r = do_request(port, "POST", "/draw", "application/json", fixed, strlen(fixed));
        assert(r.status == 200);
        free(r.body);
        assert(display_get_raw_rgb(&disp, still, sizeof(still)));
        assert(memcmp(moving, still, sizeof(still)) != 0);
        assert(memcmp(done, still, sizeof(still)) == 0);
        assert(memcmp(later, still, sizeof(still)) == 0);
    }

    server_stop(srv);
    display_destroy(&disp);
    printf("[PASS] audit 2 regressions (concurrent draw, foreign origin, SSE keep-alive, int range, scroll speed, long text, 1 MiB cap, scroll passes)\n");
}

static double test_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

static bool test_mdns_match_name(const MarkeeMdnsService *svc, void *ctx) {
    return strcmp(svc->name, (const char *)ctx) == 0;
}

static void test_mdns_discovery(void) {
    /* 1. Query packet wire encoding */
    uint8_t qpkt[256];
    size_t qlen = mdns_build_query_packet(qpkt, sizeof(qpkt), 0x1234,
                                          MARKEE_MDNS_SERVICE_TYPE, 12, true);
    assert(qlen > 16);
    assert(qpkt[0] == 0x12 && qpkt[1] == 0x34);
    assert(qpkt[4] == 0x00 && qpkt[5] == 0x01); /* QDCOUNT=1 */
    assert(qpkt[qlen - 4] == 0x00 && qpkt[qlen - 3] == 12); /* PTR */
    assert(qpkt[qlen - 2] == 0x80 && qpkt[qlen - 1] == 0x01); /* IN | QU */

    /* 2. Response packet round-trip (PTR + SRV + TXT + A) */
    uint32_t ip_net = 0;
    assert(inet_pton(AF_INET, "192.168.42.7", &ip_net) == 1);
    uint8_t rpkt[1024];
    size_t rlen = mdns_build_response_packet(
        rpkt, sizeof(rpkt), 0, "Desk Markee", "deskbox.local.",
        &ip_net, 1, 7433, 80, 24, true, 120, true);
    assert(rlen > 40);

    MarkeeMdnsService svc;
    memset(&svc, 0, sizeof(svc));
    assert(mdns_parse_response_packet(rpkt, rlen, MARKEE_MDNS_SERVICE_TYPE, &svc));
    assert(strcmp(svc.name, "Desk Markee") == 0);
    assert(strcmp(svc.host, "deskbox.local") == 0);
    assert(strcmp(svc.ip, "192.168.42.7") == 0);
    assert(svc.port == 7433);
    assert(svc.width == 80 && svc.height == 24);
    assert(svc.auth_required == true);

    /* Wrong service type should not match */
    assert(!mdns_parse_response_packet(rpkt, rlen, "_other._tcp.local.", &svc));

    /* 3. Goodbye packet (TTL=0) must be ignored */
    size_t glen = mdns_build_response_packet(
        rpkt, sizeof(rpkt), 0, "Desk Markee", "deskbox.local.",
        &ip_net, 1, 7433, 72, 16, false, 0, false);
    assert(glen > 40);
    assert(!mdns_parse_response_packet(rpkt, glen, MARKEE_MDNS_SERVICE_TYPE, &svc));

    /* 4. Malformed, truncated, and compression-loop packets must never crash or OOB-read */
    assert(!mdns_parse_response_packet(qpkt, qlen, MARKEE_MDNS_SERVICE_TYPE, &svc));
    for (size_t trunc = 0; trunc < rlen && trunc < 80; trunc++) {
        (void)mdns_parse_response_packet(rpkt, trunc, MARKEE_MDNS_SERVICE_TYPE, &svc);
    }
    uint8_t loop_pkt[24];
    memset(loop_pkt, 0, sizeof(loop_pkt));
    loop_pkt[2] = 0x84; /* QR=1 */
    loop_pkt[7] = 1;    /* ANCOUNT=1 */
    loop_pkt[12] = 0xC0;
    loop_pkt[13] = 12;  /* pointer to itself! */
    assert(!mdns_parse_response_packet(loop_pkt, sizeof(loop_pkt), MARKEE_MDNS_SERVICE_TYPE, &svc));

    /* 4b. Per-interface address selection (RFC 6762 §6.2): a Docker bridge
     * address must never be advertised on the LAN interface, and vice versa. */
    {
        struct { const char *name, *addr, *mask; bool lo; } spec[] = {
            {"lo",      "127.0.0.1",    "255.0.0.0",     true},
            {"enp1s0",  "192.168.4.23", "255.255.252.0", false},
            {"docker0", "172.17.0.1",   "255.255.0.0",   false},
            {"enp1s0",  "10.9.0.5",     "255.255.255.0", false}, /* second LAN address */
        };
        MarkeeMdnsIfAddr ifs[4];
        memset(ifs, 0, sizeof(ifs));
        for (size_t i = 0; i < 4; i++) {
            snprintf(ifs[i].name, sizeof(ifs[i].name), "%s", spec[i].name);
            assert(inet_pton(AF_INET, spec[i].addr, &ifs[i].addr) == 1);
            assert(inet_pton(AF_INET, spec[i].mask, &ifs[i].netmask) == 1);
            ifs[i].loopback = spec[i].lo;
            ifs[i].multicast = !spec[i].lo;
        }

        uint32_t out[8];
        size_t c = mdns_iface_advert_addrs(ifs, 4, "enp1s0", 0, out, 8);
        assert(c == 2 && out[0] == ifs[1].addr && out[1] == ifs[3].addr);
        c = mdns_iface_advert_addrs(ifs, 4, "docker0", 0, out, 8);
        assert(c == 1 && out[0] == ifs[2].addr);
        c = mdns_iface_advert_addrs(ifs, 4, "enp1s0", 0, out, 1); /* bounded */
        assert(c == 1 && out[0] == ifs[1].addr);
        assert(mdns_iface_advert_addrs(ifs, 4, "wlan0", 0, out, 8) == 0);

        /* Explicit --host: only that address, only on its own interface. */
        c = mdns_iface_advert_addrs(ifs, 4, "enp1s0", ifs[1].addr, out, 8);
        assert(c == 1 && out[0] == ifs[1].addr);
        assert(mdns_iface_advert_addrs(ifs, 4, "docker0", ifs[1].addr, out, 8) == 0);

        /* Unicast replies pick the interface whose subnet holds the querier. */
        uint32_t peer = 0;
        assert(inet_pton(AF_INET, "192.168.5.200", &peer) == 1); /* inside the /22 */
        assert(strcmp(mdns_iface_for_peer(ifs, 4, peer), "enp1s0") == 0);
        assert(inet_pton(AF_INET, "172.17.0.3", &peer) == 1);
        assert(strcmp(mdns_iface_for_peer(ifs, 4, peer), "docker0") == 0);
        assert(inet_pton(AF_INET, "127.0.0.1", &peer) == 1);
        assert(strcmp(mdns_iface_for_peer(ifs, 4, peer), "lo") == 0);
        assert(inet_pton(AF_INET, "8.8.8.8", &peer) == 1);
        assert(mdns_iface_for_peer(ifs, 4, peer) == NULL);

        /* Longest prefix wins when subnets overlap. */
        ifs[3].addr = ifs[1].addr ^ htonl(1U); /* 192.168.4.22 */
        assert(inet_pton(AF_INET, "255.255.255.0", &ifs[3].netmask) == 1);
        snprintf(ifs[3].name, sizeof(ifs[3].name), "vlan4");
        assert(inet_pton(AF_INET, "192.168.4.99", &peer) == 1);
        assert(strcmp(mdns_iface_for_peer(ifs, 4, peer), "vlan4") == 0);
    }

    /* 5. INI config + CLI subcommand integration */
    assert(cli_is_subcommand("discover"));
    MarkeeConfig cfg;
    markee_config_defaults(&cfg);
    assert(cfg.port == 7433);
    assert(!cfg.advertise && !cfg.host_set);
    char err[128] = {0};
    assert(markee_config_parse_string(
        "advertise = \"Studio Bar\"\nhost = 0.0.0.0\n", &cfg, err, sizeof(err)));
    assert(cfg.advertise);
    assert(cfg.host_set);
    assert(strcmp(cfg.advertise_name, "Studio Bar") == 0);

    markee_config_defaults(&cfg);
    assert(markee_config_parse_string(
        "bonjour = true\nbonjour_name = Living Room\nlabel = laptop\n", &cfg, err, sizeof(err)));
    assert(cfg.advertise);
    assert(strcmp(cfg.advertise_name, "Living Room") == 0);
    assert(strcmp(cfg.label, "laptop") == 0);

    /* 6. Live multicast advertiser + discover smoke (best-effort in restricted sandboxes) */
    MarkeeMdnsConfig mcfg = {
        .instance_name = "markee-unittest",
        .bind_host = "127.0.0.1",
        .port = 17433,
        .width = 72,
        .height = 16,
        .auth_required = true
    };
    MarkeeMdnsAdvertiser *adv = mdns_advertiser_start(&mcfg);
    if (adv) {
        assert(strcmp(mdns_advertiser_name(adv), "markee-unittest") == 0);
        MarkeeMdnsService found[MARKEE_MDNS_MAX_RESULTS];
        size_t n = mdns_discover(found, MARKEE_MDNS_MAX_RESULTS, 400);
        for (size_t i = 0; i < n; i++) {
            if (strcmp(found[i].name, "markee-unittest") == 0) {
                assert(found[i].port == 17433);
                assert(found[i].width == 72 && found[i].height == 16);
                assert(found[i].auth_required == true);
            }
        }

        /* Early stop: a matching display ends the browse well before the timeout. */
        size_t idx = SIZE_MAX;
        double t0 = test_now_ms();
        size_t n2 = mdns_discover_until(found, MARKEE_MDNS_MAX_RESULTS, 3000,
                                        test_mdns_match_name, (void *)"markee-unittest", &idx);
        double elapsed = test_now_ms() - t0;
        if (idx != SIZE_MAX) {
            assert(idx < n2);
            assert(strcmp(found[idx].name, "markee-unittest") == 0);
            assert(found[idx].port == 17433);
            assert(elapsed < 2000.0);
        }

        /* A filter that matches nothing reports no match. */
        idx = 0;
        (void)mdns_discover_until(found, MARKEE_MDNS_MAX_RESULTS, 100,
                                  test_mdns_match_name, (void *)"no-such-display", &idx);
        assert(idx == SIZE_MAX);
        mdns_advertiser_stop(adv);
    }

    printf("[PASS] mDNS/Bonjour packet codec, safety, config, and discovery\n");
}

typedef struct {
    atomic_uint count;
} TestActivityCounter;

static void test_activity_pulse_cb(void *userdata) {
    TestActivityCounter *c = (TestActivityCounter *)userdata;
    atomic_fetch_add(&c->count, 1);
}

static bool wait_for_pulses(MarkeeActivity *act, uint64_t want, int timeout_ms) {
    struct timespec ts = {.tv_sec = 0, .tv_nsec = 2000000L}; /* 2 ms */
    int waited = 0;
    while (waited < timeout_ms) {
        if (activity_pulse_count(act) >= want) return true;
        nanosleep(&ts, NULL);
        waited += 2;
    }
    return activity_pulse_count(act) >= want;
}

static void test_activity_notifier(void) {
    /* Disabled mode never starts a worker or dispatches pulses. */
    TestActivityCounter off_cnt = {0};
    MarkeeActivity *off = activity_create_custom(false, 5.0, test_activity_pulse_cb, &off_cnt);
    assert(off != NULL);
    assert(!activity_is_enabled(off));
    activity_ping(off, 1.0);
    activity_ping(off, 100.0);
    assert(activity_pulse_count(off) == 0);
    assert(atomic_load(&off_cnt.count) == 0);
    activity_destroy(off);

    /* Enabled mode pulses immediately, coalesces within cooldown, and re-pulses after. */
    TestActivityCounter cnt = {0};
    MarkeeActivity *act = activity_create_custom(true, 5.0, test_activity_pulse_cb, &cnt);
    assert(act != NULL);
    assert(activity_is_enabled(act));

    activity_ping(act, 10.0);
    assert(wait_for_pulses(act, 1, 1000));
    assert(atomic_load(&cnt.count) == 1);

    /* Bursts inside the 5.0s cooldown must not trigger additional pulses. */
    activity_ping(act, 10.1);
    activity_ping(act, 12.5);
    activity_ping(act, 14.99);
    struct timespec brief = {.tv_sec = 0, .tv_nsec = 20000000L}; /* 20 ms */
    nanosleep(&brief, NULL);
    assert(activity_pulse_count(act) == 1);
    assert(atomic_load(&cnt.count) == 1);

    /* Once cooldown elapses, the next draw event pulses again. */
    activity_ping(act, 15.0);
    assert(wait_for_pulses(act, 2, 1000));
    assert(atomic_load(&cnt.count) == 2);

    /* Clock reset/wrap also permits a fresh pulse. */
    activity_ping(act, 1.0);
    assert(wait_for_pulses(act, 3, 1000));
    assert(atomic_load(&cnt.count) == 3);

    activity_destroy(act);

    /* Confirm draw-type writes bump frames_received while autonomous ticks do not. */
    MarkeeDisplay disp;
    assert(display_init(&disp, 72, 16, true));
    uint64_t f0 = display_get_frames_received(&disp);
    display_tick(&disp, 0.5);
    display_tick(&disp, 1.0);
    assert(display_get_frames_received(&disp) == f0);

    char err[128] = {0};
    assert(draw_exec_json_ex(&disp, "[{\"op\":\"text\",\"text\":\"HI\"}]",
                             strlen("[{\"op\":\"text\",\"text\":\"HI\"}]"),
                             0.0, 1.0, NULL, err, sizeof(err)));
    uint64_t f1 = display_get_frames_received(&disp);
    assert(f1 == f0 + 1);

    /* Autonomous clear_after expiry must not look like a new draw event. */
    display_tick(&disp, 2.0);
    display_tick(&disp, 4.0);
    assert(display_get_frames_received(&disp) == f1);

    display_fill(&disp, 10, 20, 30, true);
    assert(display_get_frames_received(&disp) == f1 + 1);
    assert(display_set_pixel(&disp, 0, 0, 255, 0, 0, true) == MARKEE_OK);
    assert(display_get_frames_received(&disp) == f1 + 2);
    display_clear(&disp, true);
    assert(display_get_frames_received(&disp) == f1 + 3);
    display_destroy(&disp);

    printf("[PASS] OS activity notifier (cooldown, coalescing, draw event tracking)\n");
}

static void test_url_scheme(void) {
    MarkeeDisplay disp;
    assert(display_init(&disp, 72, 16, false));
    MarkeeAudio *audio = audio_create(false);
    assert(audio != NULL);
    MarkeeLayout layout = renderer_compute_layout(72, 16, 2.0f, MARKEE_PIXEL_SQUARE, 0.0f, 0, 0);
    MarkeeColor mono_default = {255, 191, 0};
    MarkeeUrlTarget target = {&disp, audio, &layout, &mono_default};
    char err[256] = {0};

    /* say + sound */
    assert(markee_url_dispatch("markee://say?text=Build+passed&color=green&sound=chime", &target, err, sizeof(err)));
    assert(audio_get_trigger_count(audio) == 1);
    assert(audio_get_last_alert_id(audio) == 2);

    /* notify with TTL */
    assert(markee_url_dispatch("markee://notify?text=Alert%21&ttl=3&border=red", &target, err, sizeof(err)));
    double ttl = 0.0, rem = 0.0;
    assert(display_get_notify_status(&disp, &ttl, &rem) && fabs(ttl - 3.0) < 0.01);

    /* clear */
    assert(markee_url_dispatch("markee://clear", &target, err, sizeof(err)));
    uint8_t r = 1, g = 1, b = 1;
    assert(display_get_pixel(&disp, 0, 0, &r, &g, &b) == MARKEE_OK && r == 0 && g == 0 && b == 0);

    /* timer, clock, alert */
    assert(markee_url_dispatch("markee://timer/5m?sound=bell", &target, err, sizeof(err)));
    assert(markee_url_dispatch("markee://clock?format=12h", &target, err, sizeof(err)));
    assert(markee_url_dispatch("markee://alert/3?volume=75", &target, err, sizeof(err)));
    assert(audio_get_last_alert_id(audio) == 3 && audio_get_last_volume(audio) == 75);

    /* demo, brightness, shape, case, monochrome */
    assert(markee_url_dispatch("markee://demo?active=true", &target, err, sizeof(err)));
    assert(display_is_demo_active(&disp));
    assert(markee_url_dispatch("markee://demo", &target, err, sizeof(err)));
    assert(!display_is_demo_active(&disp));

    assert(markee_url_dispatch("markee://brightness/42", &target, err, sizeof(err)));
    assert(display_get_brightness(&disp) == 42);

    assert(markee_url_dispatch("markee://shape/bulb", &target, err, sizeof(err)));
    assert(layout.pixel_shape == MARKEE_PIXEL_BULB);
    assert(markee_url_dispatch("markee://case/retro", &target, err, sizeof(err)));
    assert(layout.case_theme == MARKEE_CASE_RETRO);

    assert(markee_url_dispatch("markee://monochrome/%2300ff00", &target, err, sizeof(err)));
    bool mono_en = false;
    display_get_monochrome(&disp, &mono_en, &r, &g, &b);
    assert(mono_en && r == 0 && g == 255 && b == 0);
    assert(markee_url_dispatch("markee://monochrome/off", &target, err, sizeof(err)));
    display_get_monochrome(&disp, &mono_en, &r, &g, &b);
    assert(!mono_en);

    /* draw */
    assert(markee_url_dispatch("markee://draw?ops=%5B%7B%22op%22%3A%22pixel%22%2C%22x%22%3A0%2C%22y%22%3A0%2C%22color%22%3A%22%23ff0000%22%7D%5D",
                               &target, err, sizeof(err)));
    assert(display_get_pixel(&disp, 0, 0, &r, &g, &b) == MARKEE_OK && r == 255 && g == 0 && b == 0);

    /* invalid inputs rejected */
    assert(!markee_url_dispatch("http://say?text=hi", &target, err, sizeof(err)));
    assert(!markee_url_dispatch("markee://nope", &target, err, sizeof(err)));
    assert(!markee_url_dispatch("markee://say", &target, err, sizeof(err)));
    assert(!markee_url_dispatch("markee://say?text=a%00b", &target, err, sizeof(err)));
    assert(!markee_url_dispatch("markee://brightness/150", &target, err, sizeof(err)));

    audio_destroy(audio);
    display_destroy(&disp);
    printf("[PASS] markee:// URL scheme dispatch\n");
}

typedef struct {
    MarkeeAppQueue *q;
    atomic_bool stop;
    atomic_int count;
} AppqDrainCtx;

static bool appq_test_handler(const AppqAction *a, char *err, size_t err_size, void *user) {
    AppqDrainCtx *c = user;
    atomic_fetch_add(&c->count, 1);
    if (a->kind == APPQ_URL && a->str && strcmp(a->str, "bad") == 0) {
        snprintf(err, err_size, "bad url");
        return false;
    }
    return true;
}

static void *appq_drain_thread(void *arg) {
    AppqDrainCtx *c = arg;
    while (!atomic_load(&c->stop)) {
        appq_drain(c->q, appq_test_handler, c);
        struct timespec ts = {.tv_sec = 0, .tv_nsec = 1000000L};
        nanosleep(&ts, NULL);
    }
    return NULL;
}

static void test_appq_and_control_socket(void) {
    char err[256];

    /* 1. Fire-and-forget post, drained on the "main" thread. */
    MarkeeAppQueue *q = appq_create();
    assert(q);
    AppqDrainCtx dc = {.q = q};
    AppqAction cmd = {.kind = APPQ_COMMAND, .cmd = 3, .arg = 1};
    assert(appq_post(q, &cmd));
    assert(appq_drain(q, appq_test_handler, &dc) == 1);
    assert(atomic_load(&dc.count) == 1);

    /* 2. appq_call() with nobody draining times out, and the stale item is withdrawn. */
    assert(!appq_call(q, &cmd, 50, err, sizeof(err)));
    assert(strstr(err, "timed out") != NULL);
    assert(appq_drain(q, appq_test_handler, &dc) == 0);

    /* 3. With a drainer thread, success and the handler's error come back to the caller. */
    pthread_t th;
    assert(pthread_create(&th, NULL, appq_drain_thread, &dc) == 0);
    AppqAction good = {.kind = APPQ_URL, .str = "markee://clear"};
    assert(appq_call(q, &good, 2000, err, sizeof(err)));
    AppqAction bad = {.kind = APPQ_URL, .str = "bad"};
    assert(!appq_call(q, &bad, 2000, err, sizeof(err)));
    assert(strcmp(err, "bad url") == 0);
    atomic_store(&dc.stop, true);
    pthread_join(th, NULL);

    /* 4. A closed queue refuses new actions. */
    appq_close(q);
    assert(!appq_post(q, &cmd));
    assert(!appq_call(q, &cmd, 1000, err, sizeof(err)));
    appq_destroy(q);

    /* 5. Control socket path, listen, single-instance detection. */
    char dir[] = "/tmp/markee-ipc-XXXXXX";
    assert(mkdtemp(dir) != NULL);
    const char *old_xdg = getenv("XDG_RUNTIME_DIR");
    char saved_xdg[512] = {0};
    if (old_xdg) snprintf(saved_xdg, sizeof(saved_xdg), "%s", old_xdg);
    setenv("XDG_RUNTIME_DIR", dir, 1);

    char path[108], expect[160];
    assert(ipc_socket_path(7433, path, sizeof(path)));
    snprintf(expect, sizeof(expect), "%s/markee-7433.sock", dir);
    assert(strcmp(path, expect) == 0);

    int lfd = -1, lfd2 = -1;
    bool owned = false, owned2 = false;
    assert(ipc_listen(path, sizeof(path), &lfd, &owned) == IPC_LISTEN_OK && owned && lfd >= 0);
    struct stat st;
    assert(stat(path, &st) == 0 && S_ISSOCK(st.st_mode) && (st.st_mode & 0077) == 0);
    assert(ipc_listen(path, sizeof(path), &lfd2, &owned2) == IPC_LISTEN_IN_USE && lfd2 == -1);

    /* 6. Requests on the control socket skip the token; TCP still needs it. */
    MarkeeDisplay disp;
    assert(display_init(&disp, 72, 16, false));
    MarkeeServer *srv = server_start_ex(&disp, NULL, "127.0.0.1", 0, "tok");
    assert(srv);
    assert(server_attach_local_socket(srv, lfd, path, true));
    assert(!server_attach_local_socket(srv, lfd, path, true));  /* only once */
    HttpResp r = do_request(server_get_port(srv), "GET", "/info", NULL, NULL, 0);
    assert(r.status == 401);
    free(r.body);
    int cfd = ipc_connect(path);
    assert(cfd >= 0);
    r = do_request_on_fd(cfd, "GET", "/info", NULL, NULL, 0, false);
    assert(r.status == 200);
    free(r.body);
    close(cfd);
    char body[512];
    assert(ipc_request(path, "POST", "/clear", NULL, NULL, 0, body, sizeof(body)) == 200);

    /* 7. POST /window/raise: 503 without an action queue, 200 once the main thread drains it. */
    assert(ipc_request(path, "POST", "/window/raise", NULL, NULL, 0, body, sizeof(body)) == 503);
    q = appq_create();
    AppqDrainCtx dc2 = {.q = q};
    server_set_app_queue(srv, q);
    assert(pthread_create(&th, NULL, appq_drain_thread, &dc2) == 0);
    assert(ipc_request(path, "POST", "/window/raise", NULL, NULL, 0, body, sizeof(body)) == 200);
    assert(atomic_load(&dc2.count) == 1);
    assert(ipc_request(path, "GET", "/window/raise", NULL, NULL, 0, body, sizeof(body)) == 405);
    /* POST /url hands a markee:// link to the main thread; other schemes are refused. */
    const char *link = "markee://clear\n";
    assert(ipc_request(path, "POST", "/url", "text/plain", link, strlen(link), body, sizeof(body)) == 200);
    assert(atomic_load(&dc2.count) == 2);
    assert(ipc_request(path, "POST", "/url?url=markee%3A%2F%2Fclear", NULL, NULL, 0, body, sizeof(body)) == 200);
    assert(ipc_request(path, "POST", "/url", "text/plain", "http://x", 8, body, sizeof(body)) == 400);
    assert(ipc_request(path, "POST", "/url", NULL, NULL, 0, body, sizeof(body)) == 400);
    assert(ipc_request(path, "GET", "/url", NULL, NULL, 0, body, sizeof(body)) == 405);
    assert(atomic_load(&dc2.count) == 3);
    r = do_request(server_get_port(srv), "POST", "/window/raise", NULL, NULL, 0);
    assert(r.status == 401);  /* TCP without the token */
    free(r.body);
    atomic_store(&dc2.stop, true);
    pthread_join(th, NULL);
    appq_close(q);
    server_stop(srv);
    appq_destroy(q);
    display_destroy(&disp);
    assert(access(path, F_OK) != 0);  /* server_stop() removed the socket it owned */

    /* 8. A stale socket left by a crashed instance is replaced; a regular file is not. */
    {
        int sfd = socket(AF_UNIX, SOCK_STREAM, 0);
        struct sockaddr_un sa;
        memset(&sa, 0, sizeof(sa));
        sa.sun_family = AF_UNIX;
        snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", path);
        assert(bind(sfd, (struct sockaddr *)&sa, sizeof(sa)) == 0);
        close(sfd);  /* file stays, nobody listens */
        assert(ipc_listen(path, sizeof(path), &lfd, &owned) == IPC_LISTEN_OK && owned);
        close(lfd);
        unlink(path);
        FILE *fp = fopen(path, "w");
        assert(fp);
        fclose(fp);
        assert(ipc_listen(path, sizeof(path), &lfd, &owned) == IPC_LISTEN_ERROR);
        unlink(path);
    }

    if (old_xdg) setenv("XDG_RUNTIME_DIR", saved_xdg, 1);
    else unsetenv("XDG_RUNTIME_DIR");
    rmdir(dir);
    printf("[PASS] main-thread action queue and local control socket (trusted, single instance, stale cleanup)\n");
}

static void test_window_state_file(void) {
    char dir[] = "/tmp/markee-state-XXXXXX";
    assert(mkdtemp(dir) != NULL);
    const char *old = getenv("XDG_STATE_HOME");
    char saved[512] = {0};
    if (old) snprintf(saved, sizeof(saved), "%s", old);
    setenv("XDG_STATE_HOME", dir, 1);

    char path[1024], expect[1100];
    assert(markee_state_default_path(MARKEE_DEFAULT_PORT, path, sizeof(path)));
    snprintf(expect, sizeof(expect), "%s/markee/state.ini", dir);
    assert(strcmp(path, expect) == 0);
    char path2[1024];
    assert(markee_state_default_path(7500, path2, sizeof(path2)));
    snprintf(expect, sizeof(expect), "%s/markee/state-7500.ini", dir);
    assert(strcmp(path2, expect) == 0);

    int x = 0, y = 0;
    assert(!markee_state_load_position(path, &x, &y));  /* nothing saved yet */
    assert(markee_config_save_position(path, 120, 45));  /* creates markee/ and the file */
    assert(markee_state_load_position(path, &x, &y) && x == 120 && y == 45);
    assert(!markee_state_load_position(path2, &x, &y));  /* other ports keep their own */

    /* A hand-edited relative position is not a remembered absolute spot. */
    FILE *fp = fopen(path2, "w");
    assert(fp);
    fputs("[window]\nposition = -10,10\n", fp);
    fclose(fp);
    assert(!markee_state_load_position(path2, &x, &y));

    unlink(path);
    unlink(path2);
    snprintf(expect, sizeof(expect), "%s/markee", dir);
    rmdir(expect);
    rmdir(dir);
    if (old) setenv("XDG_STATE_HOME", saved, 1);
    else unsetenv("XDG_STATE_HOME");
    printf("[PASS] window state file (XDG_STATE_HOME, per-port, absolute positions only)\n");
}

static void test_builtin_hooks(void) {
    /* 1. JSON \uXXXX UTF-8 & surrogate pair decoding */
    {
        const char *j = "{\"s\":\"Fix\\u2014\\u201cquoted\\u201d\\u2026\\u00a0\\u0041\\uD83D\\uDE00\"}";
        JsonValue *v = json_parse(j, strlen(j), NULL, 0);
        assert(v != NULL);
        const char *s = json_as_string(json_obj_get(v, "s"));
        assert(s != NULL);
        char asc[128];
        hook_sanitize_ascii(s, asc, sizeof(asc));
        assert(strcmp(asc, "Fix-\"quoted\"... A?") == 0);
        json_free(v);
    }

    /* 2. Subcommand recognition (singular + plural aliases) */
    assert(cli_is_subcommand("claude-hook"));
    assert(cli_is_subcommand("claude-hooks"));
    assert(cli_is_subcommand("antigravity-hook"));
    assert(cli_is_subcommand("antigravity-hooks"));

    /* 3. Pure formatting helpers */
    {
        char buf[256];
        hook_elapsed_text(0.0, false, buf, sizeof(buf));
        assert(strcmp(buf, "0s") == 0);
        hook_elapsed_text(42.9, true, buf, sizeof(buf));
        assert(strcmp(buf, "42S") == 0);
        hook_elapsed_text(185.0, false, buf, sizeof(buf));
        assert(strcmp(buf, "3m05s") == 0);
        hook_elapsed_text(3900.0, true, buf, sizeof(buf));
        assert(strcmp(buf, "1H05M") == 0);

        hook_sanitize_3x5("  my_app\xe2\x80\x94test  ", buf, sizeof(buf));
        assert(strcmp(buf, "MY-APP-TEST") == 0);

        hook_sanitize_ascii("  hello\t\n\xe2\x80\x9cworld\xe2\x80\x9d\xe2\x80\xa6 \xf0\x9f\x9a\x80  ", buf, sizeof(buf));
        assert(strcmp(buf, "hello \"world\"... ?") == 0);

        hook_truncate_text("alpha beta gamma delta epsilon zeta", 20, buf, sizeof(buf));
        assert(strlen(buf) <= 20);
        assert(strstr(buf, "...") != NULL);

        const char *md =
            "```c\nint ignored = 1;\n```\n\n"
            "## First [link](https://example.com) **bold** `code`\n"
            "---\n\n"
            "- Second paragraph item\n";
        hook_clean_prose(md, 140, false, false, buf, sizeof(buf));
        assert(strcmp(buf, "First link bold code") == 0);
        hook_clean_prose(md, 140, true, false, buf, sizeof(buf));
        assert(strcmp(buf, "Second paragraph item") == 0);

        const char *xml = "<PREAMBLE>skip</PREAMBLE><USER_REQUEST>\n  Fix the parser bug\n</USER_REQUEST>";
        hook_clean_prose(xml, 140, false, true, buf, sizeof(buf));
        assert(strcmp(buf, "Fix the parser bug") == 0);

        char l1[128], l2[128];
        hook_wrap_two_lines("Edit 2: main.c, hooks.c", 59, l1, sizeof(l1), l2, sizeof(l2));
        assert(l1[0] != '\0' && l2[0] != '\0');
        assert(draw_measure_text(l1, "prop") <= 59);

        hook_build_header("myapp", "laptop", "3R 2E", 100, buf, sizeof(buf));
        assert(strcmp(buf, "LAPTOP:MYAPP 3R 2E") == 0);
        hook_build_header("very_long_project_name", "box", "1R", 59, buf, sizeof(buf));
        assert(strlen(buf) <= 14);
        assert(strncmp(buf, "BOX:", 4) == 0);
    }

    /* 4. Screen JSON builder: 2-line (72x16) and 3-line (128x32) validated via draw_exec_json */
    {
        char *ops = NULL;
        size_t ops_len = 0;
        assert(hook_build_screen_json("myapp", "desk", "2R 1E", "bolt", "#ffb000",
                                      "Edit 1: a very long filename that overflows 72px",
                                      "Ignored on 2-line", 72, 16, 5, 9, 26, 140,
                                      &ops, &ops_len));
        assert(ops != NULL && ops_len > 0);
        assert(strstr(ops, "\"scroll\":1") != NULL);
        assert(strstr(ops, "Ignored on 2-line") == NULL);

        MarkeeDisplay d2;
        assert(display_init(&d2, 72, 16, false));
        char err[256] = {0};
        int executed = 0;
        assert(draw_exec_json(&d2, ops, ops_len, &executed, err, sizeof(err)));
        assert(executed == 4);
        display_destroy(&d2);
        free(ops);

        assert(hook_build_screen_json("myapp", "", "2R 1E", "bolt", "#ffb000",
                                      "Edit 1: hooks.c",
                                      "This detail line is deliberately much longer than 115 pixels wide to scroll once",
                                      128, 32, 5, 9, 26, 140, &ops, &ops_len));
        assert(ops != NULL);
        assert(strstr(ops, "#d8e2ec") != NULL);
        assert(strstr(ops, "\"scroll\":1") != NULL);
        MarkeeDisplay d3;
        assert(display_init(&d3, 128, 32, false));
        executed = 0;
        assert(draw_exec_json(&d3, ops, ops_len, &executed, err, sizeof(err)));
        assert(executed == 5);
        display_destroy(&d3);
        free(ops);
    }

    /* 5. Live server integration: Claude Code hook & Antigravity hook */
    char tmpdir[] = "/tmp/markee-hooks-test-XXXXXX";
    assert(mkdtemp(tmpdir) != NULL);

    MarkeeDisplay disp3;
    assert(display_init(&disp3, 128, 32, false));
    MarkeeAudio *audio = audio_create(false);
    assert(audio != NULL);
    const char *tok = "hook-secret-tok";
    MarkeeServer *srv = server_start_ex(&disp3, audio, "127.0.0.1", 0, tok);
    assert(srv != NULL);
    uint16_t port = server_get_port(srv);
    char port_str[16];
    snprintf(port_str, sizeof(port_str), "%u", (unsigned)port);

    /* Create Claude transcript JSONL */
    char claude_tr[512];
    snprintf(claude_tr, sizeof(claude_tr), "%s/claude_transcript.jsonl", tmpdir);
    {
        FILE *fp = fopen(claude_tr, "wb");
        assert(fp != NULL);
        fputs("{\"message\":{\"role\":\"assistant\",\"content\":[{\"type\":\"thinking\",\"thinking\":\"First line\\n\\nChecking hooks.c now\"}]}}\n", fp);
        fclose(fp);
    }

    HookRunOpts copts = {
        .kind = MARKEE_HOOK_CLAUDE,
        .host = "127.0.0.1",
        .port = port_str,
        .token = tok,
        .label = "devbox",
        .state_dir = tmpdir,
        .mute = false,
        .allow_ipc = false,
        .mdns_retry = false,
        .discover_filter = NULL,
        .discover_timeout_ms = 200,
        .scroll_speed = 26,
        .max_chars = 140,
        .clear_after = 30.0,
        .now_override = 1000.0,
    };

    char resp[128] = "dirty";
    uint64_t f0 = display_get_frames_received(&disp3);

    const char *c_start = "{\"hook_event_name\":\"SessionStart\",\"cwd\":\"/src/markee\",\"session_id\":\"s1\"}";
    assert(hook_handle_event_json(c_start, strlen(c_start), &copts, resp, sizeof(resp)));
    assert(resp[0] == '\0');
    assert(display_get_frames_received(&disp3) > f0);

    uint64_t f1 = display_get_frames_received(&disp3);
    char c_prompt[1024];
    snprintf(c_prompt, sizeof(c_prompt),
             "{\"hook_event_name\":\"UserPromptSubmit\",\"cwd\":\"/src/markee\",\"session_id\":\"s1\","
             "\"prompt\":\"Build **native** hooks\",\"transcript_path\":\"%s\"}", claude_tr);
    assert(hook_handle_event_json(c_prompt, strlen(c_prompt), &copts, resp, sizeof(resp)));
    assert(display_get_frames_received(&disp3) > f1);

    /* PostToolUse: Read + Edit + Bash + TodoWrite + Agent + self-markee skip */
    uint64_t f2 = display_get_frames_received(&disp3);
    char c_read[1024];
    snprintf(c_read, sizeof(c_read),
             "{\"hook_event_name\":\"PostToolUse\",\"cwd\":\"/src/markee\",\"session_id\":\"s1\","
             "\"tool_name\":\"Read\",\"tool_input\":{\"file_path\":\"/src/markee/src/cli.c\"},"
             "\"transcript_path\":\"%s\"}", claude_tr);
    copts.now_override = 1003.0;
    assert(hook_handle_event_json(c_read, strlen(c_read), &copts, resp, sizeof(resp)));
    assert(display_get_frames_received(&disp3) > f2);

    /* Self-markee Bash command must be skipped without touching the display */
    uint64_t f_before_skip = display_get_frames_received(&disp3);
    const char *c_self =
        "{\"hook_event_name\":\"PostToolUse\",\"cwd\":\"/src/markee\",\"session_id\":\"s1\","
        "\"tool_name\":\"Bash\",\"tool_input\":{\"command\":\"markee say \\\"custom\\\"\"}}";
    assert(hook_handle_event_json(c_self, strlen(c_self), &copts, resp, sizeof(resp)));
    assert(display_get_frames_received(&disp3) == f_before_skip);

    const char *c_edit =
        "{\"hook_event_name\":\"PostToolUse\",\"cwd\":\"/src/markee\",\"session_id\":\"s1\","
        "\"tool_name\":\"Edit\",\"tool_input\":{\"file_path\":\"/src/markee/src/hooks.c\"}}";
    assert(hook_handle_event_json(c_edit, strlen(c_edit), &copts, resp, sizeof(resp)));
    assert(display_get_frames_received(&disp3) > f_before_skip);

    const char *c_ask =
        "{\"hook_event_name\":\"PreToolUse\",\"cwd\":\"/src/markee\",\"session_id\":\"s1\","
        "\"tool_name\":\"AskUserQuestion\",\"tool_input\":{\"questions\":[{\"question\":\"Proceed?\"}]}}";
    uint64_t f_ask = display_get_frames_received(&disp3);
    assert(hook_handle_event_json(c_ask, strlen(c_ask), &copts, resp, sizeof(resp)));
    assert(display_get_frames_received(&disp3) > f_ask);

    const char *c_fail =
        "{\"hook_event_name\":\"PostToolUseFailure\",\"cwd\":\"/src/markee\",\"session_id\":\"s1\","
        "\"tool_name\":\"Bash\",\"tool_input\":{\"command\":\"make\"},\"error\":\"build failed\"}";
    uint64_t f_fail = display_get_frames_received(&disp3);
    assert(hook_handle_event_json(c_fail, strlen(c_fail), &copts, resp, sizeof(resp)));
    assert(display_get_frames_received(&disp3) > f_fail);

    copts.now_override = 1012.0;
    const char *c_stop =
        "{\"hook_event_name\":\"Stop\",\"cwd\":\"/src/markee\",\"session_id\":\"s1\","
        "\"last_assistant_message\":\"All done.\"}";
    uint64_t f_stop = display_get_frames_received(&disp3);
    assert(hook_handle_event_json(c_stop, strlen(c_stop), &copts, resp, sizeof(resp)));
    assert(display_get_frames_received(&disp3) > f_stop);

    /* Antigravity hook lifecycle on 3-line display */
    char ag_tr[512];
    snprintf(ag_tr, sizeof(ag_tr), "%s/ag_transcript.jsonl", tmpdir);
    {
        FILE *fp = fopen(ag_tr, "wb");
        assert(fp != NULL);
        fputs("{\"step_index\":1,\"type\":\"USER_INPUT\",\"content\":\"<USER_REQUEST>Add built-in hooks</USER_REQUEST>\"}\n", fp);
        fputs("{\"step_index\":2,\"type\":\"PLANNER_RESPONSE\",\"thinking\":\"Drafting hooks.c\",\"content\":\"Implementing shared module\"}\n", fp);
        fclose(fp);
    }

    HookRunOpts aopts = copts;
    aopts.kind = MARKEE_HOOK_ANTIGRAVITY;
    aopts.now_override = 2000.0;

    const char *a_start = "{\"hookEventName\":\"SessionStart\",\"cwd\":\"/src/markee\",\"conversationId\":\"c1\"}";
    assert(hook_handle_event_json(a_start, strlen(a_start), &aopts, resp, sizeof(resp)));
    assert(strcmp(resp, "{}") == 0);

    char a_pre[1024];
    snprintf(a_pre, sizeof(a_pre),
             "{\"hookEventName\":\"PreInvocation\",\"cwd\":\"/src/markee\",\"conversationId\":\"c1\","
             "\"transcriptPath\":\"%s\"}", ag_tr);
    uint64_t af1 = display_get_frames_received(&disp3);
    assert(hook_handle_event_json(a_pre, strlen(a_pre), &aopts, resp, sizeof(resp)));
    assert(strcmp(resp, "{}") == 0);
    assert(display_get_frames_received(&disp3) > af1);

    /* PostInvocation immediately after 3-line PreInvocation must NOT re-draw same note */
    uint64_t af_dedup = display_get_frames_received(&disp3);
    char a_postinv[1024];
    snprintf(a_postinv, sizeof(a_postinv),
             "{\"hookEventName\":\"PostInvocation\",\"cwd\":\"/src/markee\",\"conversationId\":\"c1\","
             "\"transcriptPath\":\"%s\"}", ag_tr);
    aopts.now_override = 2004.0;
    assert(hook_handle_event_json(a_postinv, strlen(a_postinv), &aopts, resp, sizeof(resp)));
    assert(strcmp(resp, "{}") == 0);
    assert(display_get_frames_received(&disp3) == af_dedup);

    /* Append a new PLANNER_RESPONSE -> PostInvocation SHOULD draw */
    {
        FILE *fp = fopen(ag_tr, "ab");
        assert(fp != NULL);
        fputs("{\"step_index\":3,\"type\":\"PLANNER_RESPONSE\",\"content\":\"Running tests next\"}\n", fp);
        fclose(fp);
    }
    assert(hook_handle_event_json(a_postinv, strlen(a_postinv), &aopts, resp, sizeof(resp)));
    assert(display_get_frames_received(&disp3) > af_dedup);

    /* PreToolUse: ask_question -> allow + draw; run_command -> ask + no draw */
    uint64_t af_pre_ask = display_get_frames_received(&disp3);
    const char *a_ask =
        "{\"hookEventName\":\"PreToolUse\",\"cwd\":\"/src/markee\",\"conversationId\":\"c1\","
        "\"toolCall\":{\"name\":\"ask_question\",\"args\":{\"questions\":[{\"question\":\"Which option?\"}]}}}";
    assert(hook_handle_event_json(a_ask, strlen(a_ask), &aopts, resp, sizeof(resp)));
    assert(strcmp(resp, "{\"decision\": \"allow\"}") == 0);
    assert(display_get_frames_received(&disp3) > af_pre_ask);

    uint64_t af_pre_other = display_get_frames_received(&disp3);
    const char *a_other =
        "{\"hookEventName\":\"PreToolUse\",\"cwd\":\"/src/markee\",\"conversationId\":\"c1\","
        "\"toolCall\":{\"name\":\"run_command\",\"args\":{\"CommandLine\":\"ls\"}}}";
    assert(hook_handle_event_json(a_other, strlen(a_other), &aopts, resp, sizeof(resp)));
    assert(strcmp(resp, "{\"decision\": \"ask\"}") == 0);
    assert(display_get_frames_received(&disp3) == af_pre_other);

    /* PostToolUse with JSON-stringified CommandLine and self-markee skip */
    uint64_t af_cmd = display_get_frames_received(&disp3);
    const char *a_cmd =
        "{\"hookEventName\":\"PostToolUse\",\"cwd\":\"/src/markee\",\"conversationId\":\"c1\","
        "\"toolCall\":{\"name\":\"run_command\",\"args\":{\"CommandLine\":\"\\\"make test\\\"\",\"toolSummary\":\"Run tests\"}}}";
    assert(hook_handle_event_json(a_cmd, strlen(a_cmd), &aopts, resp, sizeof(resp)));
    assert(display_get_frames_received(&disp3) > af_cmd);

    uint64_t af_self = display_get_frames_received(&disp3);
    const char *a_self =
        "{\"hookEventName\":\"PostToolUse\",\"cwd\":\"/src/markee\",\"conversationId\":\"c1\","
        "\"toolCall\":{\"name\":\"run_command\",\"args\":{\"CommandLine\":\"\\\"markee clear\\\"\"}}}";
    assert(hook_handle_event_json(a_self, strlen(a_self), &aopts, resp, sizeof(resp)));
    assert(display_get_frames_received(&disp3) == af_self);

    /* Stop -> {"decision": "allow"} */
    aopts.now_override = 2015.0;
    const char *a_stop =
        "{\"hookEventName\":\"Stop\",\"cwd\":\"/src/markee\",\"conversationId\":\"c1\","
        "\"terminationReason\":\"COMPLETE\"}";
    uint64_t af_stop = display_get_frames_received(&disp3);
    assert(hook_handle_event_json(a_stop, strlen(a_stop), &aopts, resp, sizeof(resp)));
    assert(strcmp(resp, "{\"decision\": \"allow\"}") == 0);
    assert(display_get_frames_received(&disp3) > af_stop);

    /* Offline resilience: unreachable port still returns Antigravity decision JSON */
    HookRunOpts offline = aopts;
    offline.port = "1";
    assert(!hook_handle_event_json(a_stop, strlen(a_stop), &offline, resp, sizeof(resp)));
    assert(strcmp(resp, "{\"decision\": \"allow\"}") == 0);

    /* Invalid JSON never crashes and returns {} for Antigravity */
    assert(hook_handle_event_json("{bad json", 9, &aopts, resp, sizeof(resp)));
    assert(strcmp(resp, "{}") == 0);

    server_stop(srv);
    audio_destroy(audio);
    display_destroy(&disp3);

    /* Cleanup temp files */
    char clean_path[512];
    snprintf(clean_path, sizeof(clean_path), "%s/markee-claude-s1.json", tmpdir);
    unlink(clean_path);
    snprintf(clean_path, sizeof(clean_path), "%s/markee-antigravity-c1.json", tmpdir);
    unlink(clean_path);
    unlink(claude_tr);
    unlink(ag_tr);
    rmdir(tmpdir);

    printf("[PASS] built-in Claude Code & Antigravity hooks (helpers, 2/3-line layout, transcripts, live API, offline safety)\n");
}

typedef struct {
    int clears;
    int rects;
    int rounded_rects;
    int circles;
    int ellipses;
    int lines;
    int gradients;
    MkColor last_clear;
} MockCanvasStats;

static void mock_clear(void *ctx, MkColor c) {
    MockCanvasStats *s = (MockCanvasStats *)ctx;
    s->clears++;
    s->last_clear = c;
}
static void mock_fill_rect(void *ctx, MkRect r, MkColor c) { (void)r; (void)c; ((MockCanvasStats *)ctx)->rects++; }
static void mock_stroke_rect(void *ctx, MkRect r, float t, MkColor c) { (void)r; (void)t; (void)c; ((MockCanvasStats *)ctx)->rects++; }
static void mock_fill_rrect(void *ctx, MkRect r, float rn, int seg, MkColor c) {
    (void)r; (void)rn; (void)seg; (void)c; ((MockCanvasStats *)ctx)->rounded_rects++;
}
static void mock_stroke_rrect(void *ctx, MkRect r, float rn, int seg, float t, MkColor c) {
    (void)r; (void)rn; (void)seg; (void)t; (void)c; ((MockCanvasStats *)ctx)->rounded_rects++;
}
static void mock_grad_h(void *ctx, int x, int y, int w, int h, MkColor a, MkColor b) {
    (void)x; (void)y; (void)w; (void)h; (void)a; (void)b; ((MockCanvasStats *)ctx)->gradients++;
}
static void mock_grad_v(void *ctx, int x, int y, int w, int h, MkColor a, MkColor b) {
    (void)x; (void)y; (void)w; (void)h; (void)a; (void)b; ((MockCanvasStats *)ctx)->gradients++;
}
static void mock_fill_circle(void *ctx, float cx, float cy, float r, MkColor c) {
    (void)cx; (void)cy; (void)r; (void)c; ((MockCanvasStats *)ctx)->circles++;
}
static void mock_stroke_circle(void *ctx, float cx, float cy, float r, MkColor c) {
    (void)cx; (void)cy; (void)r; (void)c; ((MockCanvasStats *)ctx)->circles++;
}
static void mock_fill_ellipse(void *ctx, int cx, int cy, float rx, float ry, MkColor c) {
    (void)cx; (void)cy; (void)rx; (void)ry; (void)c; ((MockCanvasStats *)ctx)->ellipses++;
}
static void mock_draw_line(void *ctx, float x1, float y1, float x2, float y2, float t, MkColor c) {
    (void)x1; (void)y1; (void)x2; (void)y2; (void)t; (void)c; ((MockCanvasStats *)ctx)->lines++;
}

static void test_canvas_renderer(void) {
    uint8_t pixels[72 * 16 * 3];
    memset(pixels, 0, sizeof(pixels));
    /* Light a handful of colorful pixels so halos, cores, and animated styles all execute. */
    for (int x = 0; x < 72; x += 4) {
        size_t idx = ((size_t)4 * 72 + (size_t)x) * 3;
        pixels[idx + 0] = 255;
        pixels[idx + 1] = (uint8_t)((x * 3) & 255);
        pixels[idx + 2] = 128;
    }

    for (int shape = 0; shape < MARKEE_PIXEL_COUNT; shape++) {
        MockCanvasStats stats = {0};
        MkCanvas canvas = {
            .ctx                 = &stats,
            .clear               = mock_clear,
            .fill_rect           = mock_fill_rect,
            .stroke_rect         = mock_stroke_rect,
            .fill_rounded_rect   = mock_fill_rrect,
            .stroke_rounded_rect = mock_stroke_rrect,
            .fill_gradient_h     = mock_grad_h,
            .fill_gradient_v     = mock_grad_v,
            .fill_circle         = mock_fill_circle,
            .stroke_circle       = mock_stroke_circle,
            .fill_ellipse        = mock_fill_ellipse,
            .draw_line           = mock_draw_line,
        };
        MarkeeLayout L = renderer_compute_layout(72, 16, 1.0f, (MarkeePixelShape)shape, 100.0f, 0, 0);
        L.case_theme = (MarkeeCaseTheme)(shape % MARKEE_CASE_COUNT);
        L.borderless = (shape % 2 == 1);
        renderer_set_system_dark_mode(shape % 2 == 0);

        renderer_draw_canvas(&canvas, &L, pixels, 100, 1.0f / 60.0f, 1.25);

        assert(stats.clears == 1);
        if (L.borderless) {
            assert(stats.last_clear.a == 0);
        } else {
            assert(stats.last_clear.a == 255);
        }
        assert(stats.rounded_rects >= 10);
        assert(stats.gradients >= 1);
        if (shape == MARKEE_PIXEL_FLIPDOT) assert(stats.ellipses == 72 * 16);
        if (shape == MARKEE_PIXEL_VFD) assert(stats.lines > 0);
        if (shape == MARKEE_PIXEL_CRT) assert(stats.gradients >= 5);
    }

    printf("[PASS] decoupled MkCanvas renderer (all 10 pixel styles & case themes)\n");
}

static bool frame_has_lit_pixel(MarkeeDisplay *disp) {
    uint8_t *snap = malloc(disp->frame_bytes);
    assert(snap != NULL);
    assert(display_get_raw_rgb(disp, snap, disp->frame_bytes));
    bool lit = false;
    for (size_t i = 0; i < disp->frame_bytes && !lit; i++) lit = snap[i] != 0;
    free(snap);
    return lit;
}

/* Lua applets draw on a worker thread; under ASan on slow CI the first frame can miss
 * programs.c's 250 ms startup wait, so keep ticking at the same time until it lands. */
static bool wait_for_lit_frame(MarkeeDisplay *disp, double time_sec) {
    struct timespec nap = {.tv_sec = 0, .tv_nsec = 5000000L}; /* 5 ms */
    for (int i = 0; i < 1000; i++) {                           /* up to ~5 s */
        display_tick(disp, time_sec);
        if (frame_has_lit_pixel(disp)) return true;
        nanosleep(&nap, NULL);
    }
    return false;
}

static void test_run_programs(void) {
    /* config keys */
    MarkeeConfig cfg;
    markee_config_defaults(&cfg);
    char err[256];
    assert(markee_config_parse_string(
        "[programs]\nweather_city = San Francisco\nweather_units = f\nclock_24h = true\n"
        "sky_lat = 45.52\nsky_lon = -122.68\n",
        &cfg, err, sizeof(err)));
    assert(strcmp(cfg.weather_city, "San Francisco") == 0 && cfg.weather_fahrenheit && cfg.clock_24h);
    assert(cfg.has_sky_lat && cfg.has_sky_lon && cfg.sky_lat > 45.5 && cfg.sky_lon < -122.6);
    assert(!markee_config_parse_string("weather_units = kelvin\n", &cfg, err, sizeof(err)));
    assert(!markee_config_parse_string("sky_lat = 95.0\n", &cfg, err, sizeof(err)));
    assert(!markee_config_parse_string("sky_lon = 200.0\n", &cfg, err, sizeof(err)));

    assert(programs_parse("Clock") == MARKEE_PROG_CLOCK && programs_parse("life") == MARKEE_PROG_LIFE);
    assert(programs_parse("nope") == -1);
    assert(strcmp(programs_name(MARKEE_PROG_WEATHER), "weather") == 0 && programs_name(MARKEE_PROG_COUNT) == NULL);
    MarkeeProgramOptions none = {.weather_city = ""};
    programs_set_defaults(&none);  /* no city: weather must not start curl */

    MarkeeDisplay disp;
    assert(display_init(&disp, 72, 16, false));
    MarkeeAudio *audio = audio_create(false);
    assert(audio != NULL);
    MarkeeServer *srv = server_start_ex(&disp, audio, "127.0.0.1", 0, NULL);
    assert(srv != NULL);
    uint16_t port = server_get_port(srv);

    HttpResp r = do_request(port, "POST", "/clear", NULL, NULL, 0);
    free(r.body);
    r = do_request(port, "GET", "/run", NULL, NULL, 0);
    assert(r.status == 200);
    assert(strstr((char *)r.body, "\"running\":null") &&
           strstr((char *)r.body, "\"demo\",\"clock\",\"weather\",\"life\",\"shapes\",\"plasma\",\"jump\",\"pomodoro\",\"sky\",\"sysmon\",\"carousel\",\"now_playing\",\"uptime\",\"next_meeting\",\"git_watch\",\"pr_watch\",\"log_watch\""));
    free(r.body);

    /* clock (Lua) draws lit segments and shows up as running */
    r = do_request(port, "POST", "/run?app=clock&24h=1", NULL, NULL, 0);
    assert(r.status == 200 && strstr((char *)r.body, "\"running\":\"clock\""));
    free(r.body);
    assert(display_get_program(&disp) == MARKEE_PROG_CLOCK && !display_is_demo_active(&disp));
    assert(wait_for_lit_frame(&disp, 1.0));
    r = do_request(port, "GET", "/run", NULL, NULL, 0);
    assert(strstr((char *)r.body, "\"running\":\"clock\""));
    free(r.body);

    /* transient notification pauses clock and resumes it after TTL without stopping the Lua worker */
    r = do_request(port, "POST", "/notify", "application/json", "{\"text\":\"PING\",\"ttl\":1}", 23);
    assert(r.status == 200);
    free(r.body);
    display_tick(&disp, 1.5);
    display_tick(&disp, 3.0);
    assert(display_get_program(&disp) == MARKEE_PROG_CLOCK);
    assert(frame_has_lit_pixel(&disp));

    /* weather (Lua) without a city asks for one */
    r = do_request(port, "POST", "/run?app=weather&units=f", NULL, NULL, 0);
    assert(r.status == 200);
    free(r.body);
    assert(display_get_program(&disp) == MARKEE_PROG_WEATHER);
    assert(wait_for_lit_frame(&disp, 3.5));

    /* remaining built-in Lua applets: all 14 additional applets render immediately without error */
    const struct { const char *query; int prog; } lua_apps[] = {
        {"/run?app=life", MARKEE_PROG_LIFE},
        {"/run?app=shapes", MARKEE_PROG_SHAPES},
        {"/run?app=plasma", MARKEE_PROG_PLASMA},
        {"/run?app=jump", MARKEE_PROG_JUMP},
        {"/run?app=pomodoro", MARKEE_PROG_POMODORO},
        {"/run?app=sky", MARKEE_PROG_SKY},
        {"/run?app=sky&lat=45.52&lon=-122.68", MARKEE_PROG_SKY},
        {"/run?app=sysmon", MARKEE_PROG_SYSMON},
        {"/run?app=carousel", MARKEE_PROG_CAROUSEL},
        {"/run?app=now_playing", MARKEE_PROG_NOW_PLAYING},
        {"/run?app=uptime", MARKEE_PROG_UPTIME},
        {"/run?app=next_meeting", MARKEE_PROG_NEXT_MEETING},
        {"/run?app=git_watch", MARKEE_PROG_GIT_WATCH},
        {"/run?app=pr_watch", MARKEE_PROG_PR_WATCH},
        {"/run?app=log_watch", MARKEE_PROG_LOG_WATCH},
    };
    for (size_t i = 0; i < sizeof(lua_apps) / sizeof(lua_apps[0]); i++) {
        r = do_request(port, "POST", lua_apps[i].query, NULL, NULL, 0);
        assert(r.status == 200);
        free(r.body);
        assert(display_get_program(&disp) == lua_apps[i].prog);
        if (!wait_for_lit_frame(&disp, 4.0 + (double)i)) {
            fprintf(stderr, "no lit frame after %s\n", lua_apps[i].query);
            assert(0);
        }
    }

    /* custom Lua script file: sandbox check, json_decode, sound, melody, draw */
    char tmp_dir[] = "/tmp/markee-lua-XXXXXX";
    assert(mkdtemp(tmp_dir) != NULL);
    char script_path[256];
    snprintf(script_path, sizeof(script_path), "%s/custom_test.lua", tmp_dir);
    FILE *fp = fopen(script_path, "wb");
    assert(fp != NULL);
    const char *test_script =
        "-- title: Custom Test\n"
        "assert(io == nil, 'io must be sandboxed')\n"
        "assert(package == nil, 'package must be sandboxed')\n"
        "assert(dofile == nil and loadfile == nil, 'file loaders must be sandboxed')\n"
        "assert(os.execute == nil and os.remove == nil, 'os.execute must be sandboxed')\n"
        "local out, err = markee.exec({'sh', '-c', 'echo nope'})\n"
        "assert(out == nil and err == 'disallowed', 'exec allowlist must reject sh')\n"
        "local st = markee.sys_stats()\n"
        "assert(type(st.cpu) == 'number' and type(st.mem) == 'number' and type(st.net_kbps) == 'number')\n"
        "assert(markee.platform() == 'macos' or markee.platform() == 'linux')\n"
        "local obj = markee.json_decode('{\"n\":42,\"ok\":true}')\n"
        "assert(obj.n == 42 and obj.ok == true)\n"
        "markee.sound('ding', 50)\n"
        "markee.melody('C5:80,E5:80', 50)\n"
        "local r, g, b = markee.hsv(0.0, 1.0, 1.0)\n"
        "assert(r == 255 and g == 0 and b == 0)\n"
        "markee.draw({{op='clear'},{op='rect',x=0,y=0,w=10,h=10,fill='#00ff00'}})\n"
        "while markee.running() do if not markee.sleep(0.5) then break end end\n";
    fwrite(test_script, 1, strlen(test_script), fp);
    fclose(fp);

    uint64_t triggers_before = audio_get_trigger_count(audio);
    assert(programs_run_file(&disp, script_path, NULL, err, sizeof(err)));
    assert(display_get_program(&disp) == MARKEE_PROG_SCRIPT);
    char rname[64];
    assert(programs_get_running_name(&disp, rname, sizeof(rname)) && strcmp(rname, "custom_test") == 0);
    assert(wait_for_lit_frame(&disp, 11.0));
    assert(audio_get_trigger_count(audio) >= triggers_before + 2);

    /* runaway Lua loop aborts cleanly when replaced or shut down */
    char loop_path[256];
    snprintf(loop_path, sizeof(loop_path), "%s/loop.lua", tmp_dir);
    fp = fopen(loop_path, "wb");
    assert(fp != NULL);
    const char *loop_script =
        "markee.draw({{op='clear'},{op='pixel',x=0,y=0,color='#ff0000'}})\n"
        "while true do end\n";
    fwrite(loop_script, 1, strlen(loop_script), fp);
    fclose(fp);
    assert(programs_run_file(&disp, loop_path, NULL, err, sizeof(err)));
    r = do_request(port, "POST", "/run?app=demo", NULL, NULL, 0);
    assert(r.status == 200);
    free(r.body);
    assert(display_get_program(&disp) == MARKEE_PROG_DEMO && display_is_demo_active(&disp));

    unlink(script_path);
    unlink(loop_path);
    rmdir(tmp_dir);

    /* bad input (including path traversal and bad sky lat/lon) */
    const char *bad[] = {"/run", "/run?app=bogus", "/run?app=../etc/passwd",
                         "/run?app=weather&units=k", "/run?app=clock&24h=maybe",
                         "/run?app=sky&lat=45.0", "/run?app=sky&lat=99&lon=0",
                         "/run?app=sky&lat=0&lon=190",
                         "/run?app=weather&city=a%01b",
                         "/run?app=weather&city=aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        r = do_request(port, "POST", bad[i], NULL, NULL, 0);
        assert(r.status == 400);
        free(r.body);
    }
    r = do_request(port, "PUT", "/run?app=clock", NULL, NULL, 0);
    assert(r.status == 405);
    free(r.body);
    assert(display_get_program(&disp) == MARKEE_PROG_DEMO);  /* rejected runs change nothing */

    /* any API write stops the program */
    r = do_request(port, "POST", "/run?app=clock", NULL, NULL, 0);
    free(r.body);
    r = do_request(port, "POST", "/clear", NULL, NULL, 0);
    assert(r.status == 200);
    free(r.body);
    assert(display_get_program(&disp) == -1);

    programs_shutdown();
    server_stop(srv);
    audio_destroy(audio);
    display_destroy(&disp);
    printf("[PASS] built-in Lua programs (/run, all 7 Lua applets, sandbox, user scripts, notify pause, config)\n");
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);

    test_layout_sizing();
    test_canvas_renderer();
    test_display_and_png_roundtrip();
    test_http_socket_api();
    test_custom_resolution_api();
    test_draw_api();
    test_monochrome_filter();
    test_color_formats();
    test_audit_fixes();
    test_alert_audio_synthesis();
    test_alert_http_api();
    test_gif_decoder_crop_center_and_features();
    test_animate_http_api();
    test_draw_image_op();
    test_events_api();
    test_notify_ttl_api();
    test_debug_tick_api();
    test_draw_clear_after_api();
    test_widgets_api();
    test_ini_config();
    test_cli_client();
    test_concurrency_and_security_regressions();
    test_audit2_fixes();
    test_mdns_discovery();
    test_activity_notifier();
    test_url_scheme();
    test_appq_and_control_socket();
    test_window_state_file();
    test_builtin_hooks();
    test_run_programs();

    printf("\nAll markee tests passed!\n");
    return 0;
}
