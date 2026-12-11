/* Offscreen GPU rendering benchmark comparing the native macOS Metal backend
 * against the Raylib/OpenGL backend on identical 72x16 Markee frames.
 * Compiled twice: once with -DMK_BENCH_METAL, once with -DMK_BENCH_RAYLIB. */

#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>

#include "platform_win.h"
#include "renderer.h"

#if defined(MK_BENCH_METAL)
extern void *mk_bench_metal_target_create(int pw, int ph);
extern void mk_bench_metal_target_destroy(void *target);
extern size_t mk_bench_metal_render_frame(void *target, const MarkeeLayout *L, const uint8_t *led_px,
                                          int scale, double now, double *out_submit_us, double *out_gpu_us);
#define BENCH_BACKEND_NAME "metal"
#elif defined(MK_BENCH_RAYLIB)
#define GL_SILENCE_DEPRECATION
#include <OpenGL/gl3.h>
#include "raylib.h"
#include "rlgl.h"
#define BENCH_BACKEND_NAME "raylib"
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

static void bench_case(const char *label, MarkeePixelShape shape, float zoom, int scale,
                       const uint8_t *led_px, int warmup, int iters) {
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

#if defined(MK_BENCH_METAL)
    void *target = mk_bench_metal_target_create(pw, ph);
    if (!target) {
        fprintf(stderr, "Failed to create Metal target %dx%d\n", pw, ph);
        free(wall_us);
        free(submit_us);
        free(gpu_us);
        return;
    }
    for (int i = 0; i < warmup; i++) {
        frame_px[(i % (72 * 16)) * 3] ^= 0x55;
        mk_bench_metal_render_frame(target, &L, frame_px, scale, (double)i * (1.0 / 60.0), NULL, NULL);
    }
    double cpu0 = cpu_now_sec();
    for (int i = 0; i < iters; i++) {
        frame_px[(i % (72 * 16)) * 3] ^= 0x55;
        double t0 = now_sec();
        double sub = 0.0, gpu = 0.0;
        shapes_count = mk_bench_metal_render_frame(target, &L, frame_px, scale,
                                                   (double)(warmup + i) * (1.0 / 60.0), &sub, &gpu);
        double t1 = now_sec();
        wall_us[i] = (t1 - t0) * 1e6;
        submit_us[i] = sub;
        gpu_us[i] = gpu;
    }
    double cpu1 = cpu_now_sec();
    mk_bench_metal_target_destroy(target);
#elif defined(MK_BENCH_RAYLIB)
    RenderTexture2D rt = LoadRenderTexture(pw, ph);
    if (rt.id == 0) {
        fprintf(stderr, "Failed to create Raylib RenderTexture %dx%d\n", pw, ph);
        free(wall_us);
        free(submit_us);
        free(gpu_us);
        return;
    }
    const MkCanvas *C = mk_win_canvas();
    for (int i = 0; i < warmup; i++) {
        frame_px[(i % (72 * 16)) * 3] ^= 0x55;
        BeginTextureMode(rt);
        if (scale > 1) {
            rlPushMatrix();
            rlScalef((float)scale, (float)scale, 1.0f);
        }
        renderer_draw_canvas(C, &L, frame_px, 100, 1.0f / 60.0f, (double)i * (1.0 / 60.0));
        if (scale > 1) rlPopMatrix();
        EndTextureMode();
        glFinish();
    }
    double cpu0 = cpu_now_sec();
    for (int i = 0; i < iters; i++) {
        frame_px[(i % (72 * 16)) * 3] ^= 0x55;
        double t0 = now_sec();
        BeginTextureMode(rt);
        if (scale > 1) {
            rlPushMatrix();
            rlScalef((float)scale, (float)scale, 1.0f);
        }
        renderer_draw_canvas(C, &L, frame_px, 100, 1.0f / 60.0f, (double)(warmup + i) * (1.0 / 60.0));
        if (scale > 1) rlPopMatrix();
        EndTextureMode();
        double t_sub = now_sec();
        glFinish();
        double t1 = now_sec();
        wall_us[i] = (t1 - t0) * 1e6;
        submit_us[i] = (t_sub - t0) * 1e6;
    }
    double cpu1 = cpu_now_sec();
    UnloadRenderTexture(rt);
#endif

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
    double mean_cpu = ((cpu1 - cpu0) * 1e6) / (double)iters;
    double p50 = wall_us[iters / 2];
    double p95 = wall_us[(int)((double)(iters - 1) * 0.95)];
    double fps = mean_wall > 0.0 ? 1e6 / mean_wall : 0.0;

    printf("RESULT,%s,%s,%dx%d,%d,%.2f,%.2f,%.2f,%.2f,%.2f,%.1f,%zu,%.2f\n",
           BENCH_BACKEND_NAME, label, pw, ph, scale,
           mean_wall, p50, p95, mean_sub, mean_cpu, fps, shapes_count, mean_gpu);
    fflush(stdout);

    free(wall_us);
    free(submit_us);
    free(gpu_us);
}

int main(int argc, char **argv) {
    int iters = 120;
    int warmup = 10;
    if (argc > 1) {
        int n = atoi(argv[1]);
        if (n > 0) iters = n;
    }

    double t_init0 = now_sec();
    mk_win_init(64, 64, "markee-bench", MK_WIN_FLAG_HIDDEN, 0);
    double t_init1 = now_sec();

    uint8_t led_px[72 * 16 * 3];
    fill_test_pattern(led_px, 72, 16);

    printf("META,%s,init_ms=%.2f,retains_frame=%d\n",
           BENCH_BACKEND_NAME, (t_init1 - t_init0) * 1000.0,
           mk_win_retains_frame() ? 1 : 0);
    fflush(stdout);

    /* All 10 pixel styles at 1x and 2x Retina (default 72x16, zoom=1.0). */
    for (int s = 0; s < MARKEE_PIXEL_COUNT; s++) {
        MarkeePixelShape shape = (MarkeePixelShape)s;
        const char *name = renderer_pixel_shape_name(shape);
        char lbl1[64], lbl2[64];
        snprintf(lbl1, sizeof(lbl1), "%s@1x", name);
        snprintf(lbl2, sizeof(lbl2), "%s@2x", name);
        bench_case(lbl1, shape, 1.0f, 1, led_px, warmup, iters);
        bench_case(lbl2, shape, 1.0f, 2, led_px, warmup, iters);
    }

    /* High-zoom 2.0x Retina stress cases (large fill area). */
    bench_case("circle_z2@2x", MARKEE_PIXEL_CIRCLE, 2.0f, 2, led_px, warmup, iters);
    bench_case("bulb_z2@2x",   MARKEE_PIXEL_BULB,   2.0f, 2, led_px, warmup, iters);

    struct rusage ru;
    if (getrusage(RUSAGE_SELF, &ru) == 0) {
        /* On macOS, ru_maxrss is in bytes. */
        printf("MEM,%s,peak_rss_mb=%.2f\n", BENCH_BACKEND_NAME, (double)ru.ru_maxrss / (1024.0 * 1024.0));
    }

    mk_win_close();
    return 0;
}
