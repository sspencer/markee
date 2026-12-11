/* Offscreen GPU rendering benchmark for Markee's 72x16 LED matrix renderer.
 * Supports both macOS (Metal vs Raylib) and Linux (Raylib/OpenGL).
 * Compiled with -DMK_BENCH_METAL (macOS) or -DMK_BENCH_RAYLIB (macOS & Linux). */

#define _POSIX_C_SOURCE 200809L
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE
#endif

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>

#include "canvas_soft.h"
#include "platform_win.h"
#include "renderer.h"

#if defined(MK_BENCH_METAL)
extern void *mk_bench_metal_target_create(int pw, int ph);
extern void mk_bench_metal_target_destroy(void *target);
extern size_t mk_bench_metal_render_frame(void *target, const MarkeeLayout *L, const uint8_t *led_px,
                                          int scale, double now, double *out_submit_us, double *out_gpu_us);
#define BENCH_BACKEND_NAME "metal"
#define bench_target_create  mk_bench_metal_target_create
#define bench_target_destroy mk_bench_metal_target_destroy
#define bench_render_frame   mk_bench_metal_render_frame
#elif defined(MK_BENCH_RAYLIB)
extern bool mk_bench_raylib_is_ready(void);
extern void *mk_bench_raylib_target_create(int pw, int ph);
extern void mk_bench_raylib_target_destroy(void *target);
extern size_t mk_bench_raylib_render_frame(void *target, const MarkeeLayout *L, const uint8_t *led_px,
                                           int scale, double now, double *out_submit_us, double *out_gpu_us);
extern void mk_bench_raylib_gl_info(char *renderer_buf, size_t rcap, char *version_buf, size_t vcap);
#define BENCH_BACKEND_NAME "raylib"
#define bench_target_create  mk_bench_raylib_target_create
#define bench_target_destroy mk_bench_raylib_target_destroy
#define bench_render_frame   mk_bench_raylib_render_frame
#else
#error "Define MK_BENCH_METAL or MK_BENCH_RAYLIB"
#endif

static double now_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static double cpu_now_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static int cmp_double(const void *a, const void *b) {
    double da = *(const double *)a;
    double db = *(const double *)b;
    return (da > db) - (da < db);
}

/* Fill a realistic 72x16 LED pattern (~70% lit with varied colors, highlights, and off cells). */
static void fill_test_pattern(uint8_t *px, int w, int h) {
    memset(px, 0, (size_t)w * (size_t)h * 3U);
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            uint8_t *p = &px[(y * w + x) * 3];
            if (y == 0 || y == h - 1) {
                /* Border accent */
                p[0] = (uint8_t)(40 + (x * 3) % 215);
                p[1] = 180;
                p[2] = 255;
            } else if ((x % 6) == 0 && (y % 3) == 0) {
                /* Off cells */
                p[0] = p[1] = p[2] = 0;
            } else if (x < 24) {
                p[0] = 255;
                p[1] = (uint8_t)(40 + y * 12);
                p[2] = 20;
            } else if (x < 48) {
                p[0] = 30;
                p[1] = 240;
                p[2] = (uint8_t)(40 + y * 10);
            } else {
                p[0] = (uint8_t)(80 + (x * 7) % 175);
                p[1] = (uint8_t)(120 + (y * 8) % 135);
                p[2] = 255;
            }
        }
    }
}

static bool label_matches_filter(const char *label, const char *filter) {
    if (!filter || !*filter) return true;
    return strstr(label, filter) != NULL;
}

static void print_case_result(const char *label, int pw, int ph, int scale,
                              double *wall_us, const double *submit_us, const double *gpu_us,
                              double cpu_sec, int iters, size_t shapes_count) {
    double sum_wall = 0.0;
    double sum_sub = 0.0;
    double sum_gpu = 0.0;
    for (int i = 0; i < iters; i++) {
        sum_wall += wall_us[i];
        sum_sub += submit_us[i];
        sum_gpu += gpu_us[i];
    }
    qsort(wall_us, (size_t)iters, sizeof(double), cmp_double);

    double mean_wall = sum_wall / (double)iters;
    double mean_sub = sum_sub / (double)iters;
    double mean_gpu = sum_gpu / (double)iters;
    double mean_cpu = (cpu_sec * 1e6) / (double)iters;
    double p50 = wall_us[iters / 2];
    double p95 = wall_us[(int)((double)(iters - 1) * 0.95)];
    double fps = mean_wall > 0.0 ? 1e6 / mean_wall : 0.0;

    printf("RESULT,%s,%s,%dx%d,%d,%.2f,%.2f,%.2f,%.2f,%.2f,%.1f,%zu,%.2f\n",
           BENCH_BACKEND_NAME, label, pw, ph, scale,
           mean_wall, p50, p95, mean_sub, mean_cpu, fps, shapes_count, mean_gpu);
    fflush(stdout);
}

static void bench_case(const char *label, MarkeePixelShape shape, float zoom, int scale,
                       const uint8_t *led_px, int warmup, int iters, const char *filter) {
    if (!label_matches_filter(label, filter)) return;

    MarkeeLayout L = renderer_compute_layout(72, 16, zoom, shape, 110.0f, 0, 0);
    L.case_theme = MARKEE_CASE_CHARCOAL;
    L.borderless = false;
    renderer_apply_borderless_margins(&L);

    int pw = L.window_w * scale;
    int ph = L.window_h * scale;

    double *wall_us = malloc((size_t)iters * sizeof(double));
    double *submit_us = malloc((size_t)iters * sizeof(double));
    double *gpu_us = calloc((size_t)iters, sizeof(double));
    if (!wall_us || !submit_us || !gpu_us) {
        free(wall_us);
        free(submit_us);
        free(gpu_us);
        return;
    }

    size_t shapes_count = 0;

    /* Mutate a few LEDs each frame so benchmarks measure real animated rendering
     * rather than full-frame caching. */
    uint8_t frame_px[72 * 16 * 3];
    memcpy(frame_px, led_px, sizeof(frame_px));

    void *target = bench_target_create(pw, ph);
    if (!target) {
        fprintf(stderr, "Failed to create %s target %dx%d\n", BENCH_BACKEND_NAME, pw, ph);
        free(wall_us);
        free(submit_us);
        free(gpu_us);
        return;
    }
    for (int i = 0; i < warmup; i++) {
        frame_px[(i % (72 * 16)) * 3] ^= 0x55;
        bench_render_frame(target, &L, frame_px, scale, (double)i * (1.0 / 60.0), NULL, NULL);
    }
    double cpu0 = cpu_now_sec();
    for (int i = 0; i < iters; i++) {
        frame_px[(i % (72 * 16)) * 3] ^= 0x55;
        double t0 = now_sec();
        double sub = 0.0, gpu = 0.0;
        shapes_count = bench_render_frame(target, &L, frame_px, scale,
                                          (double)(warmup + i) * (1.0 / 60.0), &sub, &gpu);
        double t1 = now_sec();
        wall_us[i] = (t1 - t0) * 1e6;
        submit_us[i] = sub;
        gpu_us[i] = gpu;
    }
    double cpu1 = cpu_now_sec();
    bench_target_destroy(target);

    print_case_result(label, pw, ph, scale, wall_us, submit_us, gpu_us,
                      cpu1 - cpu0, iters, shapes_count);

    free(wall_us);
    free(submit_us);
    free(gpu_us);
}

/* Optional benchmark of the offscreen RGBA8 + CPU readback path (used by Linux --layer-shell). */
static void bench_readback_case(const char *label, MarkeePixelShape shape, float zoom,
                                const uint8_t *led_px, int warmup, int iters, const char *filter) {
    if (!label_matches_filter(label, filter)) return;

    MarkeeLayout L = renderer_compute_layout(72, 16, zoom, shape, 110.0f, 0, 0);
    L.case_theme = MARKEE_CASE_CHARCOAL;
    L.borderless = true;
    renderer_apply_borderless_margins(&L);

    MkOffscreenTarget *rt = mk_win_offscreen_create(L.window_w, L.window_h);
    if (!rt) {
        fprintf(stderr, "Failed to create offscreen readback target %dx%d\n", L.window_w, L.window_h);
        return;
    }

    double *wall_us = malloc((size_t)iters * sizeof(double));
    double *submit_us = malloc((size_t)iters * sizeof(double));
    double *gpu_us = calloc((size_t)iters, sizeof(double));
    if (!wall_us || !submit_us || !gpu_us) {
        mk_win_offscreen_destroy(rt);
        free(wall_us);
        free(submit_us);
        free(gpu_us);
        return;
    }

    uint8_t frame_px[72 * 16 * 3];
    memcpy(frame_px, led_px, sizeof(frame_px));

    for (int i = 0; i < warmup; i++) {
        frame_px[(i % (72 * 16)) * 3] ^= 0x55;
        const MkCanvas *C = mk_win_offscreen_begin(rt);
        if (C) {
            renderer_draw_canvas(C, &L, frame_px, 100, 1.0f / 60.0f, (double)i * (1.0 / 60.0));
            int ow = 0, oh = 0;
            bool bu = true;
            uint8_t *px = mk_win_offscreen_end_readback(rt, &ow, &oh, &bu);
            mk_win_offscreen_free_pixels(px);
        }
    }

    double cpu0 = cpu_now_sec();
    for (int i = 0; i < iters; i++) {
        frame_px[(i % (72 * 16)) * 3] ^= 0x55;
        double t0 = now_sec();
        const MkCanvas *C = mk_win_offscreen_begin(rt);
        double t_sub = t0;
        if (C) {
            renderer_draw_canvas(C, &L, frame_px, 100, 1.0f / 60.0f, (double)(warmup + i) * (1.0 / 60.0));
            t_sub = now_sec();
            int ow = 0, oh = 0;
            bool bu = true;
            uint8_t *px = mk_win_offscreen_end_readback(rt, &ow, &oh, &bu);
            mk_win_offscreen_free_pixels(px);
        }
        double t1 = now_sec();
        wall_us[i] = (t1 - t0) * 1e6;
        submit_us[i] = (t_sub - t0) * 1e6;
    }
    double cpu1 = cpu_now_sec();
    mk_win_offscreen_destroy(rt);

    print_case_result(label, L.window_w, L.window_h, 1, wall_us, submit_us, gpu_us,
                      cpu1 - cpu0, iters, 0);

    free(wall_us);
    free(submit_us);
    free(gpu_us);
}

static int verify_parity_against_soft(const uint8_t *led_px) {
    int ok = 1;
    uint8_t frame_px[72 * 16 * 3];
    memcpy(frame_px, led_px, sizeof(frame_px));

    /* Test all 10 pixel styles across all 4 case themes + borderless transparency,
     * running 3 frames per case (cold -> prefix build -> cached prefix hit). */
    const MarkeeCaseTheme themes[4] = {
        MARKEE_CASE_CHARCOAL, MARKEE_CASE_WHITE, MARKEE_CASE_ORANGE, MARKEE_CASE_RETRO
    };
    for (int s = 0; s < MARKEE_PIXEL_COUNT; s++) {
        MarkeePixelShape shape = (MarkeePixelShape)s;
        MarkeeCaseTheme theme = themes[s % 4];
        bool borderless = (s % 3 == 2);

        MarkeeLayout L = renderer_compute_layout(72, 16, 1.0f, shape, 110.0f, 0, 0);
        L.case_theme = theme;
        L.borderless = borderless;
        renderer_apply_borderless_margins(&L);

        MkOffscreenTarget *rt = mk_win_offscreen_create(L.window_w, L.window_h);
        if (!rt) {
            fprintf(stderr, "[FAIL] verify offscreen target create (%s)\n", renderer_pixel_shape_name(shape));
            return 1;
        }

        uint8_t *gpu = NULL;
        int gw = 0, gh = 0;
        bool bottom_up = true;
        for (int f = 0; f < 3; f++) {
            frame_px[(f * 7) * 3] ^= 0x55;
            if (gpu) {
                mk_win_offscreen_free_pixels(gpu);
                gpu = NULL;
            }
            const MkCanvas *C = mk_win_offscreen_begin(rt);
            if (!C) {
                ok = 0;
                break;
            }
            renderer_draw_canvas(C, &L, frame_px, 100, -1.0f, 0.0);
            gpu = mk_win_offscreen_end_readback(rt, &gw, &gh, &bottom_up);
        }
        mk_win_offscreen_destroy(rt);

        MkSoftCanvas sc;
        if (!gpu || gw != L.window_w || gh != L.window_h || !mk_soft_canvas_init(&sc, L.window_w, L.window_h)) {
            fprintf(stderr, "[FAIL] verify readback/alloc (%s)\n", renderer_pixel_shape_name(shape));
            mk_win_offscreen_free_pixels(gpu);
            return 1;
        }
        MkCanvas soft = mk_soft_canvas(&sc);
        renderer_draw_canvas(&soft, &L, frame_px, 100, -1.0f, 0.0);

        size_t total = (size_t)gw * (size_t)gh;
        double sum_diff = 0.0;
        size_t outliers = 0;
        int max_diff = 0;
        for (int y = 0; y < gh; y++) {
            int gy = bottom_up ? (gh - 1 - y) : y;
            for (int x = 0; x < gw; x++) {
                const uint8_t *g = &gpu[((size_t)gy * (size_t)gw + (size_t)x) * 4];
                const uint8_t *p = &sc.px[((size_t)y * (size_t)gw + (size_t)x) * 4];
                int dr = abs((int)g[0] - (int)p[0]);
                int dg = abs((int)g[1] - (int)p[1]);
                int db = abs((int)g[2] - (int)p[2]);
                int da = abs((int)g[3] - (int)p[3]);
                int mx = dr > dg ? dr : dg;
                if (db > mx) mx = db;
                if (da > mx) mx = da;
                sum_diff += (double)(dr + dg + db + da) * 0.25;
                if (mx > 32) outliers++;
                if (mx > max_diff) max_diff = mx;
            }
        }
        double mean_diff = sum_diff / (double)total;
        double outlier_pct = 100.0 * (double)outliers / (double)total;
        if (mean_diff > 2.5 || outlier_pct > 1.0 || max_diff > 64) {
            fprintf(stderr,
                    "[FAIL] %s (theme=%s borderless=%d): mean_diff=%.3f outliers(>32)=%.3f%% max=%d\n",
                    renderer_pixel_shape_name(shape), renderer_case_theme_name(theme),
                    borderless ? 1 : 0, mean_diff, outlier_pct, max_diff);
            ok = 0;
        } else {
            printf("[PASS] %-13s (theme=%-8s borderless=%d) mean_diff=%.3f outliers(>32)=%.3f%% max=%d\n",
                   renderer_pixel_shape_name(shape), renderer_case_theme_name(theme),
                   borderless ? 1 : 0, mean_diff, outlier_pct, max_diff);
        }

        mk_soft_canvas_free(&sc);
        mk_win_offscreen_free_pixels(gpu);
    }
    return ok ? 0 : 1;
}

static void print_usage(const char *prog) {
    fprintf(stderr,
            "Usage: %s [iters] [--iters N] [--warmup N] [--filter SUBSTR] [--readback] [--verify]\n"
            "  [iters] / --iters N  Timed frames per case (default: 120)\n"
            "  --warmup N           Warmup frames per case (default: 10)\n"
            "  --filter SUBSTR      Only run cases whose label contains SUBSTR\n"
            "  --readback           Also benchmark offscreen RGBA8 CPU readback (--layer-shell path)\n"
            "  --verify             Verify GPU output matches canvas_soft across all 10 styles & 4 themes\n",
            prog);
}

int main(int argc, char **argv) {
    int iters = 120;
    int warmup = 10;
    const char *filter = NULL;
    bool include_readback = false;
    bool verify_only = false;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            print_usage(argv[0]);
            return 0;
        } else if (strcmp(argv[i], "--iters") == 0 && i + 1 < argc) {
            int n = atoi(argv[++i]);
            if (n > 0) iters = n;
        } else if (strcmp(argv[i], "--warmup") == 0 && i + 1 < argc) {
            int n = atoi(argv[++i]);
            if (n >= 0) warmup = n;
        } else if (strcmp(argv[i], "--filter") == 0 && i + 1 < argc) {
            filter = argv[++i];
        } else if (strcmp(argv[i], "--readback") == 0) {
            include_readback = true;
        } else if (strcmp(argv[i], "--verify") == 0) {
            verify_only = true;
        } else if (argv[i][0] != '-') {
            int n = atoi(argv[i]);
            if (n > 0) iters = n;
        } else {
            fprintf(stderr, "Unknown option: %s\n", argv[i]);
            print_usage(argv[0]);
            return 2;
        }
    }

    double t_init0 = now_sec();
    mk_win_init(64, 64, "markee-bench", MK_WIN_FLAG_HIDDEN, 0);
    double t_init1 = now_sec();

#if defined(MK_BENCH_RAYLIB)
    if (!mk_bench_raylib_is_ready()) {
        fprintf(stderr, "Failed to initialize Raylib/OpenGL context (no active display?)\n");
        return 1;
    }
#endif

    uint8_t led_px[72 * 16 * 3];
    fill_test_pattern(led_px, 72, 16);

    if (verify_only) {
        int rc = verify_parity_against_soft(led_px);
        mk_win_close();
        return rc;
    }

#if defined(MK_BENCH_RAYLIB)
    char gl_renderer[256] = "";
    char gl_version[256] = "";
    mk_bench_raylib_gl_info(gl_renderer, sizeof(gl_renderer), gl_version, sizeof(gl_version));
    printf("META,%s,init_ms=%.2f,retains_frame=%d,gl_renderer=%s,gl_version=%s\n",
           BENCH_BACKEND_NAME, (t_init1 - t_init0) * 1000.0,
           mk_win_retains_frame() ? 1 : 0, gl_renderer, gl_version);
#else
    printf("META,%s,init_ms=%.2f,retains_frame=%d\n",
           BENCH_BACKEND_NAME, (t_init1 - t_init0) * 1000.0,
           mk_win_retains_frame() ? 1 : 0);
#endif
    fflush(stdout);

    /* All 10 pixel styles at 1x and 2x HiDPI (default 72x16, zoom=1.0). */
    for (int s = 0; s < MARKEE_PIXEL_COUNT; s++) {
        MarkeePixelShape shape = (MarkeePixelShape)s;
        const char *name = renderer_pixel_shape_name(shape);
        char lbl1[64], lbl2[64];
        snprintf(lbl1, sizeof(lbl1), "%s@1x", name);
        snprintf(lbl2, sizeof(lbl2), "%s@2x", name);
        bench_case(lbl1, shape, 1.0f, 1, led_px, warmup, iters, filter);
        bench_case(lbl2, shape, 1.0f, 2, led_px, warmup, iters, filter);
    }

    /* High-zoom 2.0x HiDPI stress cases (large fill area). */
    bench_case("circle_z2@2x", MARKEE_PIXEL_CIRCLE, 2.0f, 2, led_px, warmup, iters, filter);
    bench_case("bulb_z2@2x",   MARKEE_PIXEL_BULB,   2.0f, 2, led_px, warmup, iters, filter);

    if (include_readback) {
        bench_readback_case("readback_circle@1x", MARKEE_PIXEL_CIRCLE, 1.0f, led_px, warmup, iters, filter);
        bench_readback_case("readback_bulb@1x",   MARKEE_PIXEL_BULB,   1.0f, led_px, warmup, iters, filter);
    }

    struct rusage ru;
    if (getrusage(RUSAGE_SELF, &ru) == 0) {
#if defined(__APPLE__)
        /* On macOS, ru_maxrss is in bytes. */
        double rss_mb = (double)ru.ru_maxrss / (1024.0 * 1024.0);
#else
        /* On Linux/BSD, ru_maxrss is in kilobytes (KiB). */
        double rss_mb = (double)ru.ru_maxrss / 1024.0;
#endif
        printf("MEM,%s,peak_rss_mb=%.2f\n", BENCH_BACKEND_NAME, rss_mb);
    }

    mk_win_close();
    return 0;
}
