#define _POSIX_C_SOURCE 200809L

#include "platform_win.h"

#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__linux__)
#include <dlfcn.h>
#include <errno.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>
#endif

#include "raylib.h"
#include "rlgl.h"

/* ---- Linux GLFW/X11/Hyprland windowing workarounds ---- */

#if defined(__linux__)
/* ISO C11 -Wpedantic-safe dlsym loader (avoids direct void* -> fn ptr cast). */
static bool linux_load_sym(void *lib, const char *name, void *out_ptr, size_t sz) {
    void *sym = dlsym(lib, name);
    if (!sym) return false;
    memcpy(out_ptr, &sym, sz);
    return true;
}

typedef struct {
    char *res_name;
    char *res_class;
} MkXClassHint;

typedef int (*fn_x11_error_handler)(void *dpy, void *ev);
typedef void *(*fn_XOpenDisplay)(const char *name);
typedef int (*fn_XCloseDisplay)(void *dpy);
typedef int (*fn_XSetClassHint)(void *dpy, unsigned long win, MkXClassHint *hints);
typedef int (*fn_XSync)(void *dpy, int discard);
typedef fn_x11_error_handler (*fn_XSetErrorHandler)(fn_x11_error_handler handler);

static int linux_x11_ignore_error(void *dpy, void *ev) {
    (void)dpy;
    (void)ev;
    return 0;
}

/* Give X11/XWayland windows a stable WM_CLASS ("markee" / "markee-borderless")
 * instead of GLFW's default of copying the dynamic window title. */
static void linux_set_x11_wm_class(bool borderless) {
    const char *disp = getenv("DISPLAY");
    if (!disp || !*disp) return;

    void *raw = GetWindowHandle();
    if (!raw) return;

    unsigned long xid = 0;
    uintptr_t ptr_val = (uintptr_t)raw;
    if (ptr_val <= 0x1fffffffUL) {
        /* Older raylib builds returned the X11 Window XID directly as void*. */
        xid = (unsigned long)ptr_val;
    } else {
        /* raylib 5.5+/6.x returns &static_x11_window on X11. */
        memcpy(&xid, raw, sizeof(xid));
    }
    /* X11 Resource IDs are 29-bit non-zero integers; reject non-X11 handles (e.g. wl_surface*). */
    if (xid == 0 || xid > 0x1fffffffUL) return;

    void *lib = dlopen("libX11.so.6", RTLD_LAZY | RTLD_LOCAL);
    if (!lib) return;

    fn_XOpenDisplay p_open = NULL;
    fn_XCloseDisplay p_close = NULL;
    fn_XSetClassHint p_set_class = NULL;
    fn_XSync p_sync = NULL;
    fn_XSetErrorHandler p_set_err = NULL;

    if (linux_load_sym(lib, "XOpenDisplay", &p_open, sizeof(p_open)) &&
        linux_load_sym(lib, "XCloseDisplay", &p_close, sizeof(p_close)) &&
        linux_load_sym(lib, "XSetClassHint", &p_set_class, sizeof(p_set_class)) &&
        linux_load_sym(lib, "XSync", &p_sync, sizeof(p_sync)) &&
        linux_load_sym(lib, "XSetErrorHandler", &p_set_err, sizeof(p_set_err))) {
        void *dpy = p_open(NULL);
        if (dpy) {
            char res_name[] = "markee";
            char res_class_normal[] = "markee";
            char res_class_borderless[] = "markee-borderless";
            MkXClassHint hint = {
                .res_name = res_name,
                .res_class = borderless ? res_class_borderless : res_class_normal,
            };
            fn_x11_error_handler prev_err = p_set_err(linux_x11_ignore_error);
            (void)p_set_class(dpy, xid, &hint);
            (void)p_sync(dpy, 0);
            (void)p_set_err(prev_err);
            (void)p_close(dpy);
        }
    }

    (void)dlclose(lib);
}

static bool linux_hyprland_ipc_once(const char *sock_path, const char *cmd,
                                    char *resp, size_t resp_cap) {
    if (!sock_path || !*sock_path || !cmd || !*cmd) return false;

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    if (strlen(sock_path) >= sizeof(addr.sun_path)) return false;
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return false;

    struct timeval tv = {.tv_sec = 0, .tv_usec = 200000};
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return false;
    }

    size_t len = strlen(cmd);
    size_t off = 0;
    while (off < len) {
        ssize_t nw = write(fd, cmd + off, len - off);
        if (nw < 0) {
            if (errno == EINTR) continue;
            close(fd);
            return false;
        }
        off += (size_t)nw;
    }

    size_t total = 0;
    if (resp && resp_cap > 0) {
        while (total + 1 < resp_cap) {
            ssize_t nr = read(fd, resp + total, resp_cap - 1 - total);
            if (nr < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (nr == 0) break;
            total += (size_t)nr;
        }
        resp[total] = '\0';
    }
    close(fd);
    return total > 0;
}

static bool linux_hyprland_ipc(const char *cmd, char *resp, size_t resp_cap) {
    const char *sig = getenv("HYPRLAND_INSTANCE_SIGNATURE");
    if (!sig || !*sig) return false;

    char path[256];
    const char *xdg = getenv("XDG_RUNTIME_DIR");
    if (xdg && *xdg) {
        int n = snprintf(path, sizeof(path), "%s/hypr/%s/.socket.sock", xdg, sig);
        if (n > 0 && (size_t)n < sizeof(path) &&
            linux_hyprland_ipc_once(path, cmd, resp, resp_cap)) {
            return true;
        }
    }

    int n = snprintf(path, sizeof(path), "/tmp/hypr/%s/.socket.sock", sig);
    if (n > 0 && (size_t)n < sizeof(path)) {
        return linux_hyprland_ipc_once(path, cmd, resp, resp_cap);
    }
    return false;
}

static int g_hypr_borderless_retries = 0;

/* Hyprland/Omarchy titlebar plugins (e.g. hyprbars) ignore X11 _MOTIF_WM_HINTS on
 * floating XWayland windows. Ask Hyprland directly via IPC to disable decorations,
 * borders, shadows, blur, and inactive dimming for our borderless window.
 * Supports both Hyprland >= 0.57 (Lua dispatchers) and older Hyprland (/setprop). */
static bool linux_hyprland_apply_borderless(void) {
    const char *sig = getenv("HYPRLAND_INSTANCE_SIGNATURE");
    if (!sig || !*sig) return true; /* not running under Hyprland */

    long pid = (long)getpid();
    char cmd[1024];
    char resp[256];

    /* Hyprland >= 0.57 Lua dispatcher API */
    int n = snprintf(
        cmd, sizeof(cmd),
        "[[BATCH]]"
        "/dispatch hl.dsp.window.set_prop({ prop = \"decorate\", value = \"0\", window = \"pid:%ld\" });"
        "/dispatch hl.dsp.window.set_prop({ prop = \"border_size\", value = \"0\", window = \"pid:%ld\" });"
        "/dispatch hl.dsp.window.set_prop({ prop = \"no_shadow\", value = \"1\", window = \"pid:%ld\" });"
        "/dispatch hl.dsp.window.set_prop({ prop = \"no_blur\", value = \"1\", window = \"pid:%ld\" });"
        "/dispatch hl.dsp.window.set_prop({ prop = \"no_dim\", value = \"1\", window = \"pid:%ld\" })",
        pid, pid, pid, pid, pid);
    if (n > 0 && (size_t)n < sizeof(cmd) &&
        linux_hyprland_ipc(cmd, resp, sizeof(resp)) &&
        strncmp(resp, "ok", 2) == 0) {
        return true;
    }

    /* Hyprland < 0.57 legacy IPC */
    n = snprintf(cmd, sizeof(cmd),
                 "[[BATCH]]"
                 "/setprop pid:%ld decorate 0 lock;"
                 "/setprop pid:%ld border_size 0 lock;"
                 "/setprop pid:%ld no_shadow 1 lock;"
                 "/setprop pid:%ld no_blur 1 lock;"
                 "/setprop pid:%ld no_dim 1 lock",
                 pid, pid, pid, pid, pid);
    if (n > 0 && (size_t)n < sizeof(cmd) &&
        linux_hyprland_ipc(cmd, resp, sizeof(resp)) &&
        strncmp(resp, "ok", 2) == 0) {
        return true;
    }

    return false;
}
#endif

/* ---- MkCanvas implementation backed by Raylib 2D primitives ---- */

static Color to_rl_color(MkColor c) {
    return (Color){c.r, c.g, c.b, c.a};
}

static Rectangle to_rl_rect(MkRect r) {
    return (Rectangle){r.x, r.y, r.w, r.h};
}

static void rl_clear(void *ctx, MkColor color) {
    (void)ctx;
    ClearBackground(to_rl_color(color));
}

static void rl_fill_rect(void *ctx, MkRect r, MkColor color) {
    (void)ctx;
    DrawRectangleRec(to_rl_rect(r), to_rl_color(color));
}

static void rl_stroke_rect(void *ctx, MkRect r, float thick, MkColor color) {
    (void)ctx;
    DrawRectangleLinesEx(to_rl_rect(r), thick, to_rl_color(color));
}

static void rl_fill_rounded_rect(void *ctx, MkRect r, float roundness, int segments, MkColor color) {
    (void)ctx;
    DrawRectangleRounded(to_rl_rect(r), roundness, segments, to_rl_color(color));
}

static void rl_stroke_rounded_rect(void *ctx, MkRect r, float roundness, int segments, float thick, MkColor color) {
    (void)ctx;
    DrawRectangleRoundedLinesEx(to_rl_rect(r), roundness, segments, thick, to_rl_color(color));
}

static void rl_fill_gradient_h(void *ctx, int x, int y, int w, int h, MkColor left, MkColor right) {
    (void)ctx;
    DrawRectangleGradientH(x, y, w, h, to_rl_color(left), to_rl_color(right));
}

static void rl_fill_gradient_v(void *ctx, int x, int y, int w, int h, MkColor top, MkColor bottom) {
    (void)ctx;
    DrawRectangleGradientV(x, y, w, h, to_rl_color(top), to_rl_color(bottom));
}

static void rl_fill_circle(void *ctx, float cx, float cy, float radius, MkColor color) {
    (void)ctx;
    DrawCircleV((Vector2){cx, cy}, radius, to_rl_color(color));
}

static void rl_stroke_circle(void *ctx, float cx, float cy, float radius, MkColor color) {
    (void)ctx;
    DrawCircleLinesV((Vector2){cx, cy}, radius, to_rl_color(color));
}

static void rl_fill_ellipse(void *ctx, int cx, int cy, float rx, float ry, MkColor color) {
    (void)ctx;
    DrawEllipse(cx, cy, rx, ry, to_rl_color(color));
}

static void rl_draw_line(void *ctx, float x1, float y1, float x2, float y2, float thick, MkColor color) {
    (void)ctx;
    DrawLineEx((Vector2){x1, y1}, (Vector2){x2, y2}, thick, to_rl_color(color));
}

static const MkCanvas g_rl_canvas = {
    .ctx                 = NULL,
    .clear               = rl_clear,
    .fill_rect           = rl_fill_rect,
    .stroke_rect         = rl_stroke_rect,
    .fill_rounded_rect   = rl_fill_rounded_rect,
    .stroke_rounded_rect = rl_stroke_rounded_rect,
    .fill_gradient_h     = rl_fill_gradient_h,
    .fill_gradient_v     = rl_fill_gradient_v,
    .fill_circle         = rl_fill_circle,
    .stroke_circle       = rl_stroke_circle,
    .fill_ellipse        = rl_fill_ellipse,
    .draw_line           = rl_draw_line,
};

/* ---- OpenGL 3.3 Core Instanced SDF 2D Renderer + Static Prefix Cache ----
 * Batches all MkCanvas primitives into a flat array of 36-byte MkShape structs
 * and renders them via instanced GLSL 330 SDF shaders (Flat, Circle, General)
 * with bit-identical leading prefix caching (enclosure, bevels, unlit sockets).
 * Falls back cleanly to g_rl_canvas if OpenGL 3.3+ is unavailable or
 * MARKEE_GL_LEGACY=1 is set. */

#if defined(__APPLE__)
#define GL_SILENCE_DEPRECATION
#include <OpenGL/gl3.h>
#endif

typedef uint32_t MkGLenum;
typedef uint8_t  MkGLboolean;
typedef uint32_t MkGLbitfield;
typedef int32_t  MkGLint;
typedef int32_t  MkGLsizei;
typedef uint32_t MkGLuint;
typedef float    MkGLfloat;
typedef char     MkGLchar;
typedef ptrdiff_t MkGLsizeiptr;
typedef ptrdiff_t MkGLintptr;

#define MK_GL_FALSE                 0u
#define MK_GL_TRUE                  1u
#define MK_GL_TRIANGLES             0x0004u
#define MK_GL_TRIANGLE_STRIP        0x0005u
#define MK_GL_ONE                   1u
#define MK_GL_SRC_ALPHA             0x0302u
#define MK_GL_ONE_MINUS_SRC_ALPHA   0x0303u
#define MK_GL_CULL_FACE             0x0B44u
#define MK_GL_DEPTH_TEST            0x0B71u
#define MK_GL_BLEND                 0x0BE2u
#define MK_GL_SCISSOR_TEST          0x0C11u
#define MK_GL_PACK_ALIGNMENT        0x0D05u
#define MK_GL_TEXTURE_2D            0x0DE1u
#define MK_GL_UNSIGNED_BYTE         0x1401u
#define MK_GL_UNSIGNED_INT          0x1405u
#define MK_GL_FLOAT                 0x1406u
#define MK_GL_RGBA                  0x1908u
#define MK_GL_RGBA8                 0x8058u
#define MK_GL_NEAREST               0x2600
#define MK_GL_TEXTURE_MAG_FILTER    0x2800u
#define MK_GL_TEXTURE_MIN_FILTER    0x2801u
#define MK_GL_TEXTURE_WRAP_S        0x2802u
#define MK_GL_TEXTURE_WRAP_T        0x2803u
#define MK_GL_CLAMP_TO_EDGE         0x812F
#define MK_GL_COLOR_BUFFER_BIT      0x00004000u
#define MK_GL_RENDERER              0x1F01u
#define MK_GL_VERSION               0x1F02u
#define MK_GL_NO_ERROR              0u
#define MK_GL_TEXTURE0              0x84C0u
#define MK_GL_ARRAY_BUFFER          0x8892u
#define MK_GL_STREAM_DRAW           0x88E0u
#define MK_GL_FRAGMENT_SHADER       0x8B30u
#define MK_GL_VERTEX_SHADER         0x8B31u
#define MK_GL_COMPILE_STATUS        0x8B81u
#define MK_GL_LINK_STATUS           0x8B82u
#define MK_GL_FRAMEBUFFER           0x8D40u
#define MK_GL_COLOR_ATTACHMENT0     0x8CE0u
#define MK_GL_FRAMEBUFFER_COMPLETE  0x8CD5u
#define MK_GL_TIME_ELAPSED          0x88BFu
#define MK_GL_QUERY_RESULT          0x8866u

typedef void (*fn_gl_proc)(void);
typedef MkGLenum (*fn_glGetError)(void);
typedef const unsigned char *(*fn_glGetString)(MkGLenum name);
typedef void (*fn_glFinish)(void);
typedef void (*fn_glViewport)(MkGLint x, MkGLint y, MkGLsizei w, MkGLsizei h);
typedef void (*fn_glEnable)(MkGLenum cap);
typedef void (*fn_glDisable)(MkGLenum cap);
typedef void (*fn_glBlendFuncSeparate)(MkGLenum sr, MkGLenum dr, MkGLenum sa, MkGLenum da);
typedef void (*fn_glClearColor)(MkGLfloat r, MkGLfloat g, MkGLfloat b, MkGLfloat a);
typedef void (*fn_glClear)(MkGLbitfield mask);
typedef void (*fn_glPixelStorei)(MkGLenum pname, MkGLint param);
typedef void (*fn_glReadPixels)(MkGLint x, MkGLint y, MkGLsizei w, MkGLsizei h,
                                MkGLenum fmt, MkGLenum type, void *data);
typedef MkGLuint (*fn_glCreateShader)(MkGLenum type);
typedef void (*fn_glShaderSource)(MkGLuint shader, MkGLsizei count,
                                  const MkGLchar *const *str, const MkGLint *len);
typedef void (*fn_glCompileShader)(MkGLuint shader);
typedef void (*fn_glGetShaderiv)(MkGLuint shader, MkGLenum pname, MkGLint *params);
typedef void (*fn_glDeleteShader)(MkGLuint shader);
typedef MkGLuint (*fn_glCreateProgram)(void);
typedef void (*fn_glAttachShader)(MkGLuint prog, MkGLuint shader);
typedef void (*fn_glLinkProgram)(MkGLuint prog);
typedef void (*fn_glGetProgramiv)(MkGLuint prog, MkGLenum pname, MkGLint *params);
typedef void (*fn_glDeleteProgram)(MkGLuint prog);
typedef void (*fn_glUseProgram)(MkGLuint prog);
typedef MkGLint (*fn_glGetUniformLocation)(MkGLuint prog, const MkGLchar *name);
typedef void (*fn_glUniform4f)(MkGLint loc, MkGLfloat v0, MkGLfloat v1, MkGLfloat v2, MkGLfloat v3);
typedef void (*fn_glUniform1i)(MkGLint loc, MkGLint v0);
typedef void (*fn_glGenVertexArrays)(MkGLsizei n, MkGLuint *arrays);
typedef void (*fn_glDeleteVertexArrays)(MkGLsizei n, const MkGLuint *arrays);
typedef void (*fn_glBindVertexArray)(MkGLuint array);
typedef void (*fn_glGenBuffers)(MkGLsizei n, MkGLuint *buffers);
typedef void (*fn_glDeleteBuffers)(MkGLsizei n, const MkGLuint *buffers);
typedef void (*fn_glBindBuffer)(MkGLenum target, MkGLuint buffer);
typedef void (*fn_glBufferData)(MkGLenum target, MkGLsizeiptr size, const void *data, MkGLenum usage);
typedef void (*fn_glBufferSubData)(MkGLenum target, MkGLintptr offset, MkGLsizeiptr size, const void *data);
typedef void (*fn_glEnableVertexAttribArray)(MkGLuint index);
typedef void (*fn_glVertexAttribPointer)(MkGLuint idx, MkGLint size, MkGLenum type,
                                         MkGLboolean norm, MkGLsizei stride, const void *ptr);
typedef void (*fn_glVertexAttribIPointer)(MkGLuint idx, MkGLint size, MkGLenum type,
                                          MkGLsizei stride, const void *ptr);
typedef void (*fn_glVertexAttribDivisor)(MkGLuint idx, MkGLuint divisor);
typedef void (*fn_glDrawArrays)(MkGLenum mode, MkGLint first, MkGLsizei count);
typedef void (*fn_glDrawArraysInstanced)(MkGLenum mode, MkGLint first, MkGLsizei count, MkGLsizei primcount);
typedef void (*fn_glGenFramebuffers)(MkGLsizei n, MkGLuint *ids);
typedef void (*fn_glDeleteFramebuffers)(MkGLsizei n, const MkGLuint *ids);
typedef void (*fn_glBindFramebuffer)(MkGLenum target, MkGLuint fb);
typedef void (*fn_glFramebufferTexture2D)(MkGLenum target, MkGLenum att, MkGLenum textarget,
                                          MkGLuint tex, MkGLint level);
typedef MkGLenum (*fn_glCheckFramebufferStatus)(MkGLenum target);
typedef void (*fn_glGenTextures)(MkGLsizei n, MkGLuint *textures);
typedef void (*fn_glDeleteTextures)(MkGLsizei n, const MkGLuint *textures);
typedef void (*fn_glBindTexture)(MkGLenum target, MkGLuint texture);
typedef void (*fn_glActiveTexture)(MkGLenum texture);
typedef void (*fn_glTexImage2D)(MkGLenum target, MkGLint level, MkGLint internalfmt,
                                MkGLsizei w, MkGLsizei h, MkGLint border,
                                MkGLenum fmt, MkGLenum type, const void *data);
typedef void (*fn_glTexParameteri)(MkGLenum target, MkGLenum pname, MkGLint param);
typedef void (*fn_glGenQueries)(MkGLsizei n, MkGLuint *ids);
typedef void (*fn_glDeleteQueries)(MkGLsizei n, const MkGLuint *ids);
typedef void (*fn_glBeginQuery)(MkGLenum target, MkGLuint id);
typedef void (*fn_glEndQuery)(MkGLenum target);
typedef void (*fn_glGetQueryObjectui64v)(MkGLuint id, MkGLenum pname, uint64_t *params);

typedef struct {
    bool loaded;
    bool core_ok;
    bool timer_ok;
    fn_glGetError GetError;
    fn_glGetString GetString;
    fn_glFinish Finish;
    fn_glViewport Viewport;
    fn_glEnable Enable;
    fn_glDisable Disable;
    fn_glBlendFuncSeparate BlendFuncSeparate;
    fn_glClearColor ClearColor;
    fn_glClear Clear;
    fn_glPixelStorei PixelStorei;
    fn_glReadPixels ReadPixels;
    fn_glCreateShader CreateShader;
    fn_glShaderSource ShaderSource;
    fn_glCompileShader CompileShader;
    fn_glGetShaderiv GetShaderiv;
    fn_glDeleteShader DeleteShader;
    fn_glCreateProgram CreateProgram;
    fn_glAttachShader AttachShader;
    fn_glLinkProgram LinkProgram;
    fn_glGetProgramiv GetProgramiv;
    fn_glDeleteProgram DeleteProgram;
    fn_glUseProgram UseProgram;
    fn_glGetUniformLocation GetUniformLocation;
    fn_glUniform4f Uniform4f;
    fn_glUniform1i Uniform1i;
    fn_glGenVertexArrays GenVertexArrays;
    fn_glDeleteVertexArrays DeleteVertexArrays;
    fn_glBindVertexArray BindVertexArray;
    fn_glGenBuffers GenBuffers;
    fn_glDeleteBuffers DeleteBuffers;
    fn_glBindBuffer BindBuffer;
    fn_glBufferData BufferData;
    fn_glBufferSubData BufferSubData;
    fn_glEnableVertexAttribArray EnableVertexAttribArray;
    fn_glVertexAttribPointer VertexAttribPointer;
    fn_glVertexAttribIPointer VertexAttribIPointer;
    fn_glVertexAttribDivisor VertexAttribDivisor;
    fn_glDrawArrays DrawArrays;
    fn_glDrawArraysInstanced DrawArraysInstanced;
    fn_glGenFramebuffers GenFramebuffers;
    fn_glDeleteFramebuffers DeleteFramebuffers;
    fn_glBindFramebuffer BindFramebuffer;
    fn_glFramebufferTexture2D FramebufferTexture2D;
    fn_glCheckFramebufferStatus CheckFramebufferStatus;
    fn_glGenTextures GenTextures;
    fn_glDeleteTextures DeleteTextures;
    fn_glBindTexture BindTexture;
    fn_glActiveTexture ActiveTexture;
    fn_glTexImage2D TexImage2D;
    fn_glTexParameteri TexParameteri;
    fn_glGenQueries GenQueries;
    fn_glDeleteQueries DeleteQueries;
    fn_glBeginQuery BeginQuery;
    fn_glEndQuery EndQuery;
    fn_glGetQueryObjectui64v GetQueryObjectui64v;
} MkGlProcs;

static MkGlProcs g_gl = {0};

#if defined(__linux__)
typedef fn_gl_proc (*fn_glx_get_proc)(const unsigned char *name);
typedef fn_gl_proc (*fn_egl_get_proc)(const char *name);

static fn_gl_proc mk_gl_load_proc(const char *name, void *lib_self, void *lib_gl, void *lib_egl,
                                  fn_glx_get_proc glx_get, fn_egl_get_proc egl_get) {
    if (glx_get) {
        fn_gl_proc p = glx_get((const unsigned char *)name);
        if (p) return p;
    }
    if (egl_get) {
        fn_gl_proc p = egl_get(name);
        if (p) return p;
    }
    fn_gl_proc p = NULL;
    if (lib_gl && linux_load_sym(lib_gl, name, &p, sizeof(p))) return p;
    if (lib_egl && linux_load_sym(lib_egl, name, &p, sizeof(p))) return p;
    if (lib_self && linux_load_sym(lib_self, name, &p, sizeof(p))) return p;
    return NULL;
}
#endif

static void mk_gl_load_procs(void) {
    if (g_gl.loaded) return;
    g_gl.loaded = true;

#if defined(__APPLE__)
    g_gl.GetError                = glGetError;
    g_gl.GetString               = glGetString;
    g_gl.Finish                  = glFinish;
    g_gl.Viewport                = glViewport;
    g_gl.Enable                  = glEnable;
    g_gl.Disable                 = glDisable;
    g_gl.BlendFuncSeparate       = glBlendFuncSeparate;
    g_gl.ClearColor              = glClearColor;
    g_gl.Clear                   = glClear;
    g_gl.PixelStorei             = glPixelStorei;
    g_gl.ReadPixels              = glReadPixels;
    g_gl.CreateShader            = glCreateShader;
    g_gl.ShaderSource            = glShaderSource;
    g_gl.CompileShader           = glCompileShader;
    g_gl.GetShaderiv             = glGetShaderiv;
    g_gl.DeleteShader            = glDeleteShader;
    g_gl.CreateProgram           = glCreateProgram;
    g_gl.AttachShader            = glAttachShader;
    g_gl.LinkProgram             = glLinkProgram;
    g_gl.GetProgramiv            = glGetProgramiv;
    g_gl.DeleteProgram           = glDeleteProgram;
    g_gl.UseProgram              = glUseProgram;
    g_gl.GetUniformLocation      = glGetUniformLocation;
    g_gl.Uniform4f               = glUniform4f;
    g_gl.Uniform1i               = glUniform1i;
    g_gl.GenVertexArrays         = glGenVertexArrays;
    g_gl.DeleteVertexArrays      = glDeleteVertexArrays;
    g_gl.BindVertexArray         = glBindVertexArray;
    g_gl.GenBuffers              = glGenBuffers;
    g_gl.DeleteBuffers           = glDeleteBuffers;
    g_gl.BindBuffer              = glBindBuffer;
    g_gl.BufferData              = glBufferData;
    g_gl.BufferSubData           = glBufferSubData;
    g_gl.EnableVertexAttribArray = glEnableVertexAttribArray;
    g_gl.VertexAttribPointer     = glVertexAttribPointer;
    g_gl.VertexAttribIPointer    = glVertexAttribIPointer;
    g_gl.VertexAttribDivisor     = glVertexAttribDivisor;
    g_gl.DrawArrays              = glDrawArrays;
    g_gl.DrawArraysInstanced     = glDrawArraysInstanced;
    g_gl.GenFramebuffers         = glGenFramebuffers;
    g_gl.DeleteFramebuffers      = glDeleteFramebuffers;
    g_gl.BindFramebuffer         = glBindFramebuffer;
    g_gl.FramebufferTexture2D    = glFramebufferTexture2D;
    g_gl.CheckFramebufferStatus  = glCheckFramebufferStatus;
    g_gl.GenTextures             = glGenTextures;
    g_gl.DeleteTextures          = glDeleteTextures;
    g_gl.BindTexture             = glBindTexture;
    g_gl.ActiveTexture           = glActiveTexture;
    g_gl.TexImage2D              = glTexImage2D;
    g_gl.TexParameteri           = glTexParameteri;
    g_gl.GenQueries              = glGenQueries;
    g_gl.DeleteQueries           = glDeleteQueries;
    g_gl.BeginQuery              = glBeginQuery;
    g_gl.EndQuery                = glEndQuery;
    g_gl.GetQueryObjectui64v     = glGetQueryObjectui64v;
#elif defined(__linux__)
    void *lib_self = dlopen(NULL, RTLD_LAZY);
    void *lib_gl = dlopen("libGL.so.1", RTLD_LAZY | RTLD_LOCAL);
    void *lib_egl = dlopen("libEGL.so.1", RTLD_LAZY | RTLD_LOCAL);

    fn_glx_get_proc glx_get = NULL;
    fn_egl_get_proc egl_get = NULL;
    if (lib_gl) {
        if (!linux_load_sym(lib_gl, "glXGetProcAddressARB", &glx_get, sizeof(glx_get))) {
            (void)linux_load_sym(lib_gl, "glXGetProcAddress", &glx_get, sizeof(glx_get));
        }
    }
    if (!glx_get && lib_self) {
        if (!linux_load_sym(lib_self, "glXGetProcAddressARB", &glx_get, sizeof(glx_get))) {
            (void)linux_load_sym(lib_self, "glXGetProcAddress", &glx_get, sizeof(glx_get));
        }
    }
    if (lib_egl) {
        (void)linux_load_sym(lib_egl, "eglGetProcAddress", &egl_get, sizeof(egl_get));
    }
    if (!egl_get && lib_self) {
        (void)linux_load_sym(lib_self, "eglGetProcAddress", &egl_get, sizeof(egl_get));
    }

#define LOAD_GL(field, sym) \
    g_gl.field = (fn_##sym)mk_gl_load_proc(#sym, lib_self, lib_gl, lib_egl, glx_get, egl_get)

    LOAD_GL(GetError, glGetError);
    LOAD_GL(GetString, glGetString);
    LOAD_GL(Finish, glFinish);
    LOAD_GL(Viewport, glViewport);
    LOAD_GL(Enable, glEnable);
    LOAD_GL(Disable, glDisable);
    LOAD_GL(BlendFuncSeparate, glBlendFuncSeparate);
    LOAD_GL(ClearColor, glClearColor);
    LOAD_GL(Clear, glClear);
    LOAD_GL(PixelStorei, glPixelStorei);
    LOAD_GL(ReadPixels, glReadPixels);
    LOAD_GL(CreateShader, glCreateShader);
    LOAD_GL(ShaderSource, glShaderSource);
    LOAD_GL(CompileShader, glCompileShader);
    LOAD_GL(GetShaderiv, glGetShaderiv);
    LOAD_GL(DeleteShader, glDeleteShader);
    LOAD_GL(CreateProgram, glCreateProgram);
    LOAD_GL(AttachShader, glAttachShader);
    LOAD_GL(LinkProgram, glLinkProgram);
    LOAD_GL(GetProgramiv, glGetProgramiv);
    LOAD_GL(DeleteProgram, glDeleteProgram);
    LOAD_GL(UseProgram, glUseProgram);
    LOAD_GL(GetUniformLocation, glGetUniformLocation);
    LOAD_GL(Uniform4f, glUniform4f);
    LOAD_GL(Uniform1i, glUniform1i);
    LOAD_GL(GenVertexArrays, glGenVertexArrays);
    LOAD_GL(DeleteVertexArrays, glDeleteVertexArrays);
    LOAD_GL(BindVertexArray, glBindVertexArray);
    LOAD_GL(GenBuffers, glGenBuffers);
    LOAD_GL(DeleteBuffers, glDeleteBuffers);
    LOAD_GL(BindBuffer, glBindBuffer);
    LOAD_GL(BufferData, glBufferData);
    LOAD_GL(BufferSubData, glBufferSubData);
    LOAD_GL(EnableVertexAttribArray, glEnableVertexAttribArray);
    LOAD_GL(VertexAttribPointer, glVertexAttribPointer);
    LOAD_GL(VertexAttribIPointer, glVertexAttribIPointer);
    LOAD_GL(VertexAttribDivisor, glVertexAttribDivisor);
    LOAD_GL(DrawArrays, glDrawArrays);
    LOAD_GL(DrawArraysInstanced, glDrawArraysInstanced);
    LOAD_GL(GenFramebuffers, glGenFramebuffers);
    LOAD_GL(DeleteFramebuffers, glDeleteFramebuffers);
    LOAD_GL(BindFramebuffer, glBindFramebuffer);
    LOAD_GL(FramebufferTexture2D, glFramebufferTexture2D);
    LOAD_GL(CheckFramebufferStatus, glCheckFramebufferStatus);
    LOAD_GL(GenTextures, glGenTextures);
    LOAD_GL(DeleteTextures, glDeleteTextures);
    LOAD_GL(BindTexture, glBindTexture);
    LOAD_GL(ActiveTexture, glActiveTexture);
    LOAD_GL(TexImage2D, glTexImage2D);
    LOAD_GL(TexParameteri, glTexParameteri);
    LOAD_GL(GenQueries, glGenQueries);
    LOAD_GL(DeleteQueries, glDeleteQueries);
    LOAD_GL(BeginQuery, glBeginQuery);
    LOAD_GL(EndQuery, glEndQuery);
    LOAD_GL(GetQueryObjectui64v, glGetQueryObjectui64v);
#undef LOAD_GL
#endif

    g_gl.core_ok = (g_gl.GetError && g_gl.Viewport && g_gl.Enable && g_gl.Disable &&
                    g_gl.BlendFuncSeparate && g_gl.ClearColor && g_gl.Clear &&
                    g_gl.PixelStorei && g_gl.ReadPixels &&
                    g_gl.CreateShader && g_gl.ShaderSource && g_gl.CompileShader &&
                    g_gl.GetShaderiv && g_gl.DeleteShader &&
                    g_gl.CreateProgram && g_gl.AttachShader && g_gl.LinkProgram &&
                    g_gl.GetProgramiv && g_gl.DeleteProgram && g_gl.UseProgram &&
                    g_gl.GetUniformLocation && g_gl.Uniform4f && g_gl.Uniform1i &&
                    g_gl.GenVertexArrays && g_gl.DeleteVertexArrays && g_gl.BindVertexArray &&
                    g_gl.GenBuffers && g_gl.DeleteBuffers && g_gl.BindBuffer &&
                    g_gl.BufferData && g_gl.BufferSubData &&
                    g_gl.EnableVertexAttribArray && g_gl.VertexAttribPointer &&
                    g_gl.VertexAttribIPointer && g_gl.VertexAttribDivisor &&
                    g_gl.DrawArrays && g_gl.DrawArraysInstanced &&
                    g_gl.GenFramebuffers && g_gl.DeleteFramebuffers && g_gl.BindFramebuffer &&
                    g_gl.FramebufferTexture2D && g_gl.CheckFramebufferStatus &&
                    g_gl.GenTextures && g_gl.DeleteTextures && g_gl.BindTexture &&
                    g_gl.ActiveTexture && g_gl.TexImage2D && g_gl.TexParameteri);

    g_gl.timer_ok = (g_gl.GenQueries && g_gl.DeleteQueries &&
                     g_gl.BeginQuery && g_gl.EndQuery && g_gl.GetQueryObjectui64v);
}

typedef enum {
    MK_SHAPE_RRECT   = 0,
    MK_SHAPE_STROKE  = 1,
    MK_SHAPE_ELLIPSE = 2,
    MK_SHAPE_GRAD_H  = 3,
    MK_SHAPE_GRAD_V  = 4,
    MK_SHAPE_LINE    = 5,
    MK_SHAPE_CIRCLE  = 6,
} MkGlShapeKind;

typedef struct {
    float cx;
    float cy;
    float hx;
    float hy;
    float radius;
    float stroke;
    uint8_t r0, g0, b0, a0;
    uint8_t r1, g1, b1, a1;
    uint32_t kind;
} MkGlShape;

_Static_assert(sizeof(MkGlShape) == 36, "MkGlShape layout must match GLSL attributes");

#define MK_GL_VBO_RING 3

typedef struct {
    bool ready;
    bool win_frame_active;
    bool offscreen_active;

    MkGLuint prog_general;
    MkGLint loc_vp_general;
    MkGLuint prog_flat;
    MkGLint loc_vp_flat;
    MkGLuint prog_circle;
    MkGLint loc_vp_circle;
    MkGLuint prog_blit;
    MkGLint loc_tex_blit;

    MkGLuint vao;
    MkGLuint vbo[MK_GL_VBO_RING];
    size_t vbo_cap[MK_GL_VBO_RING];
    int vbo_idx;

    MkGLuint prefix_fbo;
    MkGLuint prefix_tex;
    int prefix_tex_w;
    int prefix_tex_h;
    int prefix_w;
    int prefix_h;
    float prefix_scale;
    float prefix_clear[4];
    size_t prefix_len;

    MkGlShape *shapes;
    size_t shape_count;
    size_t shape_cap;
    float clear_color[4];

    MkGlShape *prev_shapes;
    size_t prev_count;
    size_t prev_cap;
} MkGlSdfState;

static MkGlSdfState g_gl_sdf = {0};

static const char *const kGlVsGeneral =
    "#version 330 core\n"
    "layout(location = 0) in vec4 a_geom;\n"
    "layout(location = 1) in vec2 a_params;\n"
    "layout(location = 2) in vec4 a_col0;\n"
    "layout(location = 3) in vec4 a_col1;\n"
    "layout(location = 4) in uint a_kind;\n"
    "uniform vec4 u_vp;\n"
    "out vec4 v_col;\n"
    "out vec2 v_local;\n"
    "flat out vec2 v_half_size;\n"
    "flat out float v_radius;\n"
    "flat out float v_stroke;\n"
    "flat out float v_half_px;\n"
    "flat out uint v_kind;\n"
    "void main() {\n"
    "    uint vid = uint(gl_VertexID);\n"
    "    vec2 corner = vec2((vid & 1u) != 0u ? 1.0 : -1.0,\n"
    "                       (vid & 2u) != 0u ? 1.0 : -1.0);\n"
    "    vec2 pos;\n"
    "    float pad = u_vp.z + 0.25;\n"
    "    if (a_kind == 5u) {\n"
    "        float len = length(a_geom.zw);\n"
    "        vec2 dir = a_geom.zw / max(len, 1e-6);\n"
    "        vec2 perp = vec2(-dir.y, dir.x);\n"
    "        vec2 bh = vec2(len + a_params.x, a_params.x);\n"
    "        vec2 loc = corner * (bh + pad);\n"
    "        pos = a_geom.xy + dir * loc.x + perp * loc.y;\n"
    "        v_col = a_col0;\n"
    "        v_local = loc;\n"
    "        v_half_size = bh;\n"
    "        v_radius = a_params.x;\n"
    "        v_stroke = 0.0;\n"
    "        v_kind = 0u;\n"
    "    } else {\n"
    "        float p = (a_kind == 3u || a_kind == 4u) ? 0.0 : pad;\n"
    "        vec2 hs = a_geom.zw;\n"
    "        vec2 loc = corner * (hs + p);\n"
    "        pos = a_geom.xy + loc;\n"
    "        if (a_kind == 3u)      v_col = (vid & 1u) != 0u ? a_col1 : a_col0;\n"
    "        else if (a_kind == 4u) v_col = (vid & 2u) != 0u ? a_col1 : a_col0;\n"
    "        else                   v_col = a_col0;\n"
    "        v_local = loc;\n"
    "        v_half_size = hs;\n"
    "        v_radius = a_params.x;\n"
    "        v_stroke = a_params.y;\n"
    "        v_kind = a_kind;\n"
    "    }\n"
    "    v_half_px = u_vp.z;\n"
    "    gl_Position = vec4((pos.x / u_vp.x) * 2.0 - 1.0,\n"
    "                       1.0 - (pos.y / u_vp.y) * 2.0,\n"
    "                       0.0, 1.0);\n"
    "}\n";

static const char *const kGlFsGeneral =
    "#version 330 core\n"
    "in vec4 v_col;\n"
    "in vec2 v_local;\n"
    "flat in vec2 v_half_size;\n"
    "flat in float v_radius;\n"
    "flat in float v_stroke;\n"
    "flat in float v_half_px;\n"
    "flat in uint v_kind;\n"
    "out vec4 fragColor;\n"
    "float sdRoundedBox(vec2 p, vec2 b, float r) {\n"
    "    vec2 q = abs(p) - (b - r);\n"
    "    return length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - r;\n"
    "}\n"
    "void main() {\n"
    "    if (v_kind == 3u || v_kind == 4u) {\n"
    "        fragColor = v_col;\n"
    "        return;\n"
    "    }\n"
    "    float d;\n"
    "    if (v_kind == 6u) {\n"
    "        d = length(v_local) - v_radius;\n"
    "    } else if (v_kind == 2u) {\n"
    "        vec2 r = max(v_half_size, vec2(1e-4));\n"
    "        vec2 q = v_local / r;\n"
    "        float k = length(q);\n"
    "        float gk = length(q / r);\n"
    "        d = (k > 1e-4) ? (k * (k - 1.0) / max(gk, 1e-4)) : -min(r.x, r.y);\n"
    "    } else {\n"
    "        d = sdRoundedBox(v_local, v_half_size, v_radius);\n"
    "        if (v_kind == 1u) {\n"
    "            float d_in = sdRoundedBox(v_local,\n"
    "                                      max(v_half_size - v_stroke, 0.0),\n"
    "                                      max(v_radius - v_stroke, 0.0));\n"
    "            d = max(d, -d_in);\n"
    "        }\n"
    "    }\n"
    "    float cov = 1.0 - smoothstep(-v_half_px, v_half_px, d);\n"
    "    fragColor = vec4(v_col.rgb, v_col.a * cov);\n"
    "}\n";

static const char *const kGlVsFlat =
    "#version 330 core\n"
    "layout(location = 0) in vec4 a_geom;\n"
    "layout(location = 2) in vec4 a_col0;\n"
    "layout(location = 3) in vec4 a_col1;\n"
    "layout(location = 4) in uint a_kind;\n"
    "uniform vec4 u_vp;\n"
    "out vec4 v_col;\n"
    "void main() {\n"
    "    uint vid = uint(gl_VertexID);\n"
    "    vec2 corner = vec2((vid & 1u) != 0u ? 1.0 : -1.0,\n"
    "                       (vid & 2u) != 0u ? 1.0 : -1.0);\n"
    "    vec2 pos = a_geom.xy + corner * a_geom.zw;\n"
    "    v_col = (a_kind == 3u)\n"
    "          ? ((vid & 1u) != 0u ? a_col1 : a_col0)\n"
    "          : ((vid & 2u) != 0u ? a_col1 : a_col0);\n"
    "    gl_Position = vec4((pos.x / u_vp.x) * 2.0 - 1.0,\n"
    "                       1.0 - (pos.y / u_vp.y) * 2.0,\n"
    "                       0.0, 1.0);\n"
    "}\n";

static const char *const kGlFsFlat =
    "#version 330 core\n"
    "in vec4 v_col;\n"
    "out vec4 fragColor;\n"
    "void main() {\n"
    "    fragColor = v_col;\n"
    "}\n";

static const char *const kGlVsCircle =
    "#version 330 core\n"
    "layout(location = 0) in vec4 a_geom;\n"
    "layout(location = 1) in vec2 a_params;\n"
    "layout(location = 2) in vec4 a_col0;\n"
    "uniform vec4 u_vp;\n"
    "flat out vec4 v_col;\n"
    "out vec2 v_local;\n"
    "flat out float v_r_sq;\n"
    "flat out float v_inv_2r;\n"
    "flat out float v_half_px;\n"
    "void main() {\n"
    "    uint vid = uint(gl_VertexID);\n"
    "    float r = a_params.x;\n"
    "    float pad = u_vp.z + 0.25;\n"
    "    vec2 corner = vec2((vid & 1u) != 0u ? 1.0 : -1.0,\n"
    "                       (vid & 2u) != 0u ? 1.0 : -1.0);\n"
    "    vec2 loc = corner * (r + pad);\n"
    "    vec2 pos = a_geom.xy + loc;\n"
    "    v_col = a_col0;\n"
    "    v_local = loc;\n"
    "    v_r_sq = r * r;\n"
    "    v_inv_2r = 0.5 / max(r, 1e-4);\n"
    "    v_half_px = u_vp.z;\n"
    "    gl_Position = vec4((pos.x / u_vp.x) * 2.0 - 1.0,\n"
    "                       1.0 - (pos.y / u_vp.y) * 2.0,\n"
    "                       0.0, 1.0);\n"
    "}\n";

static const char *const kGlFsCircle =
    "#version 330 core\n"
    "flat in vec4 v_col;\n"
    "in vec2 v_local;\n"
    "flat in float v_r_sq;\n"
    "flat in float v_inv_2r;\n"
    "flat in float v_half_px;\n"
    "out vec4 fragColor;\n"
    "void main() {\n"
    "    float d = (dot(v_local, v_local) - v_r_sq) * v_inv_2r;\n"
    "    float cov = 1.0 - smoothstep(-v_half_px, v_half_px, d);\n"
    "    fragColor = vec4(v_col.rgb, v_col.a * cov);\n"
    "}\n";

static const char *const kGlVsBlit =
    "#version 330 core\n"
    "void main() {\n"
    "    uint vid = uint(gl_VertexID);\n"
    "    vec2 uv = vec2(float((vid << 1u) & 2u), float(vid & 2u));\n"
    "    gl_Position = vec4(uv * 2.0 - 1.0, 0.0, 1.0);\n"
    "}\n";

static const char *const kGlFsBlit =
    "#version 330 core\n"
    "uniform sampler2D u_tex;\n"
    "out vec4 fragColor;\n"
    "void main() {\n"
    "    fragColor = texelFetch(u_tex, ivec2(gl_FragCoord.xy), 0);\n"
    "}\n";

static MkGLuint gl_compile_shader(MkGLenum type, const char *src) {
    MkGLuint sh = g_gl.CreateShader(type);
    if (sh == 0) return 0;
    g_gl.ShaderSource(sh, 1, &src, NULL);
    g_gl.CompileShader(sh);
    MkGLint ok = 0;
    g_gl.GetShaderiv(sh, MK_GL_COMPILE_STATUS, &ok);
    if (!ok) {
        g_gl.DeleteShader(sh);
        return 0;
    }
    return sh;
}

static MkGLuint gl_link_program(const char *vs_src, const char *fs_src) {
    MkGLuint vs = gl_compile_shader(MK_GL_VERTEX_SHADER, vs_src);
    if (vs == 0) return 0;
    MkGLuint fs = gl_compile_shader(MK_GL_FRAGMENT_SHADER, fs_src);
    if (fs == 0) {
        g_gl.DeleteShader(vs);
        return 0;
    }
    MkGLuint prog = g_gl.CreateProgram();
    if (prog == 0) {
        g_gl.DeleteShader(vs);
        g_gl.DeleteShader(fs);
        return 0;
    }
    g_gl.AttachShader(prog, vs);
    g_gl.AttachShader(prog, fs);
    g_gl.LinkProgram(prog);
    g_gl.DeleteShader(vs);
    g_gl.DeleteShader(fs);
    MkGLint ok = 0;
    g_gl.GetProgramiv(prog, MK_GL_LINK_STATUS, &ok);
    if (!ok) {
        g_gl.DeleteProgram(prog);
        return 0;
    }
    return prog;
}

static void gl_sdf_bind_attribs(size_t base_shape_idx) {
    size_t base = base_shape_idx * sizeof(MkGlShape);
    MkGLsizei stride = (MkGLsizei)sizeof(MkGlShape);
    g_gl.VertexAttribPointer(0, 4, MK_GL_FLOAT, MK_GL_FALSE, stride,
                             (const void *)(uintptr_t)(base + offsetof(MkGlShape, cx)));
    g_gl.VertexAttribPointer(1, 2, MK_GL_FLOAT, MK_GL_FALSE, stride,
                             (const void *)(uintptr_t)(base + offsetof(MkGlShape, radius)));
    g_gl.VertexAttribPointer(2, 4, MK_GL_UNSIGNED_BYTE, MK_GL_TRUE, stride,
                             (const void *)(uintptr_t)(base + offsetof(MkGlShape, r0)));
    g_gl.VertexAttribPointer(3, 4, MK_GL_UNSIGNED_BYTE, MK_GL_TRUE, stride,
                             (const void *)(uintptr_t)(base + offsetof(MkGlShape, r1)));
    g_gl.VertexAttribIPointer(4, 1, MK_GL_UNSIGNED_INT, stride,
                              (const void *)(uintptr_t)(base + offsetof(MkGlShape, kind)));
}

static void gl_sdf_shutdown(void) {
    if (g_gl.core_ok && IsWindowReady()) {
        if (g_gl_sdf.prefix_fbo) g_gl.DeleteFramebuffers(1, &g_gl_sdf.prefix_fbo);
        if (g_gl_sdf.prefix_tex) g_gl.DeleteTextures(1, &g_gl_sdf.prefix_tex);
        for (int i = 0; i < MK_GL_VBO_RING; i++) {
            if (g_gl_sdf.vbo[i]) g_gl.DeleteBuffers(1, &g_gl_sdf.vbo[i]);
        }
        if (g_gl_sdf.vao) g_gl.DeleteVertexArrays(1, &g_gl_sdf.vao);
        if (g_gl_sdf.prog_general) g_gl.DeleteProgram(g_gl_sdf.prog_general);
        if (g_gl_sdf.prog_flat) g_gl.DeleteProgram(g_gl_sdf.prog_flat);
        if (g_gl_sdf.prog_circle) g_gl.DeleteProgram(g_gl_sdf.prog_circle);
        if (g_gl_sdf.prog_blit) g_gl.DeleteProgram(g_gl_sdf.prog_blit);
    }
    free(g_gl_sdf.shapes);
    free(g_gl_sdf.prev_shapes);
    memset(&g_gl_sdf, 0, sizeof(g_gl_sdf));
}

static bool gl_sdf_init(void) {
    const char *legacy = getenv("MARKEE_GL_LEGACY");
    if (legacy && legacy[0] == '1' && legacy[1] == '\0') {
        return false;
    }

    mk_gl_load_procs();
    if (!g_gl.core_ok) return false;

    while (g_gl.GetError() != MK_GL_NO_ERROR) {}

    g_gl_sdf.prog_general = gl_link_program(kGlVsGeneral, kGlFsGeneral);
    if (!g_gl_sdf.prog_general) {
        gl_sdf_shutdown();
        return false;
    }
    g_gl_sdf.loc_vp_general = g_gl.GetUniformLocation(g_gl_sdf.prog_general, "u_vp");

    g_gl_sdf.prog_flat = gl_link_program(kGlVsFlat, kGlFsFlat);
    if (g_gl_sdf.prog_flat) {
        g_gl_sdf.loc_vp_flat = g_gl.GetUniformLocation(g_gl_sdf.prog_flat, "u_vp");
    }

    g_gl_sdf.prog_circle = gl_link_program(kGlVsCircle, kGlFsCircle);
    if (g_gl_sdf.prog_circle) {
        g_gl_sdf.loc_vp_circle = g_gl.GetUniformLocation(g_gl_sdf.prog_circle, "u_vp");
    }

    g_gl_sdf.prog_blit = gl_link_program(kGlVsBlit, kGlFsBlit);
    if (g_gl_sdf.prog_blit) {
        g_gl_sdf.loc_tex_blit = g_gl.GetUniformLocation(g_gl_sdf.prog_blit, "u_tex");
    }

    g_gl.GenVertexArrays(1, &g_gl_sdf.vao);
    g_gl.GenBuffers(MK_GL_VBO_RING, g_gl_sdf.vbo);
    if (!g_gl_sdf.vao || !g_gl_sdf.vbo[0]) {
        gl_sdf_shutdown();
        return false;
    }

    g_gl.BindVertexArray(g_gl_sdf.vao);
    g_gl.BindBuffer(MK_GL_ARRAY_BUFFER, g_gl_sdf.vbo[0]);
    for (MkGLuint i = 0; i < 5; i++) {
        g_gl.EnableVertexAttribArray(i);
        g_gl.VertexAttribDivisor(i, 1);
    }
    gl_sdf_bind_attribs(0);
    g_gl.BindVertexArray(0);
    g_gl.BindBuffer(MK_GL_ARRAY_BUFFER, 0);

    g_gl_sdf.ready = true;
    return true;
}

/* ---- GL SDF MkCanvas callbacks (accumulate 36-byte shapes on CPU) ---- */

static inline void gl_emit_shape(float cx, float cy, float hx, float hy,
                                 float radius, float stroke,
                                 MkColor c0, MkColor c1, MkGlShapeKind kind) {
    if (g_gl_sdf.shape_count >= g_gl_sdf.shape_cap) {
        size_t next_cap = g_gl_sdf.shape_cap ? g_gl_sdf.shape_cap * 2U : 8192U;
        MkGlShape *nb = realloc(g_gl_sdf.shapes, next_cap * sizeof(MkGlShape));
        if (!nb) return;
        g_gl_sdf.shapes = nb;
        g_gl_sdf.shape_cap = next_cap;
    }
    g_gl_sdf.shapes[g_gl_sdf.shape_count++] = (MkGlShape){
        cx, cy, hx, hy, radius, stroke,
        c0.r, c0.g, c0.b, c0.a,
        c1.r, c1.g, c1.b, c1.a,
        (uint32_t)kind
    };
}

static float gl_rounded_radius(float w, float h, float roundness) {
    if (w <= 0.0f || h <= 0.0f || roundness <= 0.0f) return 0.0f;
    float short_side = w < h ? w : h;
    float max_r = short_side * 0.5f;
    float r = roundness * max_r;
    if (r > max_r) r = max_r;
    return r <= 0.01f ? 0.0f : r;
}

static void gl_cv_clear(void *ctx, MkColor color) {
    (void)ctx;
    float a = (float)color.a / 255.0f;
    g_gl_sdf.clear_color[0] = ((float)color.r / 255.0f) * a;
    g_gl_sdf.clear_color[1] = ((float)color.g / 255.0f) * a;
    g_gl_sdf.clear_color[2] = ((float)color.b / 255.0f) * a;
    g_gl_sdf.clear_color[3] = a;
    g_gl_sdf.shape_count = 0;
}

static void gl_cv_fill_rect(void *ctx, MkRect r, MkColor color) {
    (void)ctx;
    if (r.w <= 0.0f || r.h <= 0.0f || color.a == 0) return;
    gl_emit_shape(r.x + r.w * 0.5f, r.y + r.h * 0.5f, r.w * 0.5f, r.h * 0.5f,
                  0.0f, 0.0f, color, color, MK_SHAPE_GRAD_H);
}

static void gl_cv_stroke_rect(void *ctx, MkRect r, float thick, MkColor color) {
    (void)ctx;
    if (r.w <= 0.0f || r.h <= 0.0f || thick <= 0.0f || color.a == 0) return;
    if (thick * 2.0f >= r.w || thick * 2.0f >= r.h) {
        gl_cv_fill_rect(ctx, r, color);
        return;
    }
    gl_emit_shape(r.x + r.w * 0.5f, r.y + r.h * 0.5f, r.w * 0.5f, r.h * 0.5f,
                  0.0f, thick, color, color, MK_SHAPE_STROKE);
}

static void gl_cv_fill_rounded_rect(void *ctx, MkRect r, float roundness, int segments, MkColor color) {
    (void)ctx;
    (void)segments;
    if (r.w <= 0.0f || r.h <= 0.0f || color.a == 0) return;
    float rad = gl_rounded_radius(r.w, r.h, roundness);
    if (rad <= 0.0f) {
        gl_cv_fill_rect(ctx, r, color);
        return;
    }
    gl_emit_shape(r.x + r.w * 0.5f, r.y + r.h * 0.5f, r.w * 0.5f, r.h * 0.5f,
                  rad, 0.0f, color, color, MK_SHAPE_RRECT);
}

static void gl_cv_stroke_rounded_rect(void *ctx, MkRect r, float roundness, int segments, float thick, MkColor color) {
    if (r.w <= 0.0f || r.h <= 0.0f || thick <= 0.0f || color.a == 0) return;
    if (thick * 2.0f >= r.w || thick * 2.0f >= r.h) {
        gl_cv_fill_rounded_rect(ctx, r, roundness, segments, color);
        return;
    }
    float rad = gl_rounded_radius(r.w, r.h, roundness);
    gl_emit_shape(r.x + r.w * 0.5f, r.y + r.h * 0.5f, r.w * 0.5f, r.h * 0.5f,
                  rad, thick, color, color, MK_SHAPE_STROKE);
}

static void gl_cv_fill_gradient_h(void *ctx, int x, int y, int w, int h, MkColor left, MkColor right) {
    (void)ctx;
    if (w <= 0 || h <= 0 || (left.a == 0 && right.a == 0)) return;
    float hw = (float)w * 0.5f;
    float hh = (float)h * 0.5f;
    gl_emit_shape((float)x + hw, (float)y + hh, hw, hh, 0.0f, 0.0f, left, right, MK_SHAPE_GRAD_H);
}

static void gl_cv_fill_gradient_v(void *ctx, int x, int y, int w, int h, MkColor top, MkColor bottom) {
    (void)ctx;
    if (w <= 0 || h <= 0 || (top.a == 0 && bottom.a == 0)) return;
    float hw = (float)w * 0.5f;
    float hh = (float)h * 0.5f;
    gl_emit_shape((float)x + hw, (float)y + hh, hw, hh, 0.0f, 0.0f, top, bottom, MK_SHAPE_GRAD_V);
}

static void gl_cv_fill_circle(void *ctx, float cx, float cy, float radius, MkColor color) {
    (void)ctx;
    if (radius <= 0.0f || color.a == 0) return;
    gl_emit_shape(cx, cy, radius, radius, radius, 0.0f, color, color, MK_SHAPE_CIRCLE);
}

static void gl_cv_stroke_circle(void *ctx, float cx, float cy, float radius, MkColor color) {
    (void)ctx;
    if (radius <= 0.0f || color.a == 0) return;
    float r_out = radius + 0.5f;
    if (radius <= 0.5f) {
        gl_emit_shape(cx, cy, r_out, r_out, r_out, 0.0f, color, color, MK_SHAPE_RRECT);
        return;
    }
    gl_emit_shape(cx, cy, r_out, r_out, r_out, 1.0f, color, color, MK_SHAPE_STROKE);
}

static void gl_cv_fill_ellipse(void *ctx, int cx, int cy, float rx, float ry, MkColor color) {
    (void)ctx;
    if (rx <= 0.0f || ry <= 0.0f || color.a == 0) return;
    gl_emit_shape((float)cx, (float)cy, rx, ry, 0.0f, 0.0f, color, color, MK_SHAPE_ELLIPSE);
}

static void gl_cv_draw_line(void *ctx, float x1, float y1, float x2, float y2, float thick, MkColor color) {
    (void)ctx;
    if (thick <= 0.0f || color.a == 0) return;
    float dx = x2 - x1;
    float dy = y2 - y1;
    if (dx * dx + dy * dy <= 1e-12f) return;
    float cx = (x1 + x2) * 0.5f;
    float cy = (y1 + y2) * 0.5f;
    float ht = thick * 0.5f;
    if (fabsf(dy) <= 1e-6f) {
        gl_emit_shape(cx, cy, fabsf(dx) * 0.5f + ht, ht, ht, 0.0f, color, color, MK_SHAPE_RRECT);
        return;
    }
    if (fabsf(dx) <= 1e-6f) {
        gl_emit_shape(cx, cy, ht, fabsf(dy) * 0.5f + ht, ht, 0.0f, color, color, MK_SHAPE_RRECT);
        return;
    }
    gl_emit_shape(cx, cy, dx * 0.5f, dy * 0.5f, ht, 0.0f, color, color, MK_SHAPE_LINE);
}

static const MkCanvas g_gl_canvas = {
    .ctx                 = NULL,
    .clear               = gl_cv_clear,
    .fill_rect           = gl_cv_fill_rect,
    .stroke_rect         = gl_cv_stroke_rect,
    .fill_rounded_rect   = gl_cv_fill_rounded_rect,
    .stroke_rounded_rect = gl_cv_stroke_rounded_rect,
    .fill_gradient_h     = gl_cv_fill_gradient_h,
    .fill_gradient_v     = gl_cv_fill_gradient_v,
    .fill_circle         = gl_cv_fill_circle,
    .stroke_circle       = gl_cv_stroke_circle,
    .fill_ellipse        = gl_cv_fill_ellipse,
    .draw_line           = gl_cv_draw_line,
};

/* ---- OpenGL SDF batching, prefix caching, and frame submission ---- */

static bool gl_clear_equal(const float a[4], const float b[4]) {
    return a[0] == b[0] && a[1] == b[1] && a[2] == b[2] && a[3] == b[3];
}

static size_t gl_find_common_prefix(const MkGlShape *a, size_t na, const MkGlShape *b, size_t nb) {
    size_t n = na < nb ? na : nb;
    size_t i = 0;
    while (i < n && memcmp(&a[i], &b[i], sizeof(MkGlShape)) == 0) {
        i++;
    }
    return i;
}

static void gl_save_prev_shapes(const MkGlShape *shapes, size_t count) {
    if (count == 0) {
        g_gl_sdf.prev_count = 0;
        return;
    }
    if (count > g_gl_sdf.prev_cap) {
        size_t next_cap = g_gl_sdf.prev_cap ? g_gl_sdf.prev_cap : 8192U;
        while (next_cap < count) next_cap *= 2U;
        MkGlShape *nb = realloc(g_gl_sdf.prev_shapes, next_cap * sizeof(MkGlShape));
        if (!nb) return;
        g_gl_sdf.prev_shapes = nb;
        g_gl_sdf.prev_cap = next_cap;
    }
    memcpy(g_gl_sdf.prev_shapes, shapes, count * sizeof(MkGlShape));
    g_gl_sdf.prev_count = count;
}

static bool gl_ensure_prefix_target(int pw, int ph) {
    if (g_gl_sdf.prefix_fbo && g_gl_sdf.prefix_tex &&
        g_gl_sdf.prefix_tex_w == pw && g_gl_sdf.prefix_tex_h == ph) {
        return true;
    }
    if (g_gl_sdf.prefix_fbo) {
        g_gl.DeleteFramebuffers(1, &g_gl_sdf.prefix_fbo);
        g_gl_sdf.prefix_fbo = 0;
    }
    if (g_gl_sdf.prefix_tex) {
        g_gl.DeleteTextures(1, &g_gl_sdf.prefix_tex);
        g_gl_sdf.prefix_tex = 0;
    }
    g_gl_sdf.prefix_tex_w = 0;
    g_gl_sdf.prefix_tex_h = 0;

    MkGLuint tex = 0, fbo = 0;
    g_gl.GenTextures(1, &tex);
    g_gl.BindTexture(MK_GL_TEXTURE_2D, tex);
    g_gl.TexParameteri(MK_GL_TEXTURE_2D, MK_GL_TEXTURE_MIN_FILTER, MK_GL_NEAREST);
    g_gl.TexParameteri(MK_GL_TEXTURE_2D, MK_GL_TEXTURE_MAG_FILTER, MK_GL_NEAREST);
    g_gl.TexParameteri(MK_GL_TEXTURE_2D, MK_GL_TEXTURE_WRAP_S, MK_GL_CLAMP_TO_EDGE);
    g_gl.TexParameteri(MK_GL_TEXTURE_2D, MK_GL_TEXTURE_WRAP_T, MK_GL_CLAMP_TO_EDGE);
    g_gl.TexImage2D(MK_GL_TEXTURE_2D, 0, (MkGLint)MK_GL_RGBA8, pw, ph, 0,
                    MK_GL_RGBA, MK_GL_UNSIGNED_BYTE, NULL);
    g_gl.BindTexture(MK_GL_TEXTURE_2D, 0);

    g_gl.GenFramebuffers(1, &fbo);
    g_gl.BindFramebuffer(MK_GL_FRAMEBUFFER, fbo);
    g_gl.FramebufferTexture2D(MK_GL_FRAMEBUFFER, MK_GL_COLOR_ATTACHMENT0, MK_GL_TEXTURE_2D, tex, 0);
    MkGLenum status = g_gl.CheckFramebufferStatus(MK_GL_FRAMEBUFFER);
    g_gl.BindFramebuffer(MK_GL_FRAMEBUFFER, 0);

    if (status != MK_GL_FRAMEBUFFER_COMPLETE) {
        g_gl.DeleteFramebuffers(1, &fbo);
        g_gl.DeleteTextures(1, &tex);
        return false;
    }

    g_gl_sdf.prefix_fbo = fbo;
    g_gl_sdf.prefix_tex = tex;
    g_gl_sdf.prefix_tex_w = pw;
    g_gl_sdf.prefix_tex_h = ph;
    return true;
}

static inline int gl_shape_pipe_class(const MkGlShape *s) {
    if ((s->kind == MK_SHAPE_GRAD_H || s->kind == MK_SHAPE_GRAD_V) && g_gl_sdf.prog_flat) return 1;
    if (s->kind == MK_SHAPE_CIRCLE && s->radius >= 1.5f && s->radius <= 128.0f && g_gl_sdf.prog_circle) return 2;
    return 0;
}

static void gl_sdf_upload_and_draw_runs(const MkGlShape *shapes, size_t count,
                                        float vp0, float vp1, float vp2) {
    if (count == 0 || !shapes) return;

    int slot = g_gl_sdf.vbo_idx;
    g_gl_sdf.vbo_idx = (slot + 1) % MK_GL_VBO_RING;
    MkGLuint vbo = g_gl_sdf.vbo[slot];
    size_t bytes = count * sizeof(MkGlShape);

    g_gl.BindBuffer(MK_GL_ARRAY_BUFFER, vbo);
    if (bytes > g_gl_sdf.vbo_cap[slot]) {
        size_t cap = g_gl_sdf.vbo_cap[slot] ? g_gl_sdf.vbo_cap[slot] : 8192U * sizeof(MkGlShape);
        while (cap < bytes) cap *= 2U;
        g_gl.BufferData(MK_GL_ARRAY_BUFFER, (MkGLsizeiptr)cap, NULL, MK_GL_STREAM_DRAW);
        g_gl_sdf.vbo_cap[slot] = cap;
    } else {
        /* Orphan old storage so the driver never stalls waiting on in-flight GPU reads. */
        g_gl.BufferData(MK_GL_ARRAY_BUFFER, (MkGLsizeiptr)g_gl_sdf.vbo_cap[slot], NULL, MK_GL_STREAM_DRAW);
    }
    g_gl.BufferSubData(MK_GL_ARRAY_BUFFER, 0, (MkGLsizeiptr)bytes, shapes);

    int active_pipe = -1;
    bool vp_set[3] = {false, false, false};

    size_t i = 0;
    while (i < count) {
        int cls = gl_shape_pipe_class(&shapes[i]);
        size_t j = i + 1;
        if (cls != 0) {
            while (j < count && gl_shape_pipe_class(&shapes[j]) == cls) j++;
            if (j - i < 32) cls = 0;
        }
        if (cls == 0) {
            while (j < count) {
                int c2 = gl_shape_pipe_class(&shapes[j]);
                if (c2 != 0) {
                    size_t k = j + 1;
                    while (k < count && k - j < 32 && gl_shape_pipe_class(&shapes[k]) == c2) k++;
                    if (k - j >= 32) break;
                    j = k;
                } else {
                    j++;
                }
            }
        }
        if (cls != active_pipe) {
            MkGLuint prog = (cls == 1) ? g_gl_sdf.prog_flat
                          : (cls == 2) ? g_gl_sdf.prog_circle
                                       : g_gl_sdf.prog_general;
            g_gl.UseProgram(prog);
            if (!vp_set[cls]) {
                MkGLint loc = (cls == 1) ? g_gl_sdf.loc_vp_flat
                            : (cls == 2) ? g_gl_sdf.loc_vp_circle
                                         : g_gl_sdf.loc_vp_general;
                g_gl.Uniform4f(loc, vp0, vp1, vp2, 0.0f);
                vp_set[cls] = true;
            }
            active_pipe = cls;
        }
        gl_sdf_bind_attribs(i);
        g_gl.DrawArraysInstanced(MK_GL_TRIANGLE_STRIP, 0, 4, (MkGLsizei)(j - i));
        i = j;
    }
}

static void gl_sdf_render_to_fbo(MkGLuint dst_fbo, int pw, int ph,
                                 int logical_w, int logical_h, float scale) {
    if (!g_gl_sdf.ready || pw <= 0 || ph <= 0 || logical_w <= 0 || logical_h <= 0) return;
    if (scale <= 0.0f) scale = 1.0f;

    const MkGlShape *shapes = g_gl_sdf.shapes;
    size_t shape_count = g_gl_sdf.shape_count;
    float vp0 = (float)logical_w;
    float vp1 = (float)logical_h;
    float vp2 = 0.5f / scale;

    bool cache_meta_ok = (g_gl_sdf.prog_blit != 0 &&
                          g_gl_sdf.prefix_w == pw && g_gl_sdf.prefix_h == ph &&
                          fabsf(g_gl_sdf.prefix_scale - scale) < 0.001f &&
                          gl_clear_equal(g_gl_sdf.prefix_clear, g_gl_sdf.clear_color));
    if (!cache_meta_ok) {
        g_gl_sdf.prefix_len = 0;
        g_gl_sdf.prev_count = 0;
    }

    size_t use_prefix = 0;
    bool need_build_prefix = false;

    if (g_gl_sdf.prog_blit && shapes && shape_count > 0) {
        if (g_gl_sdf.prefix_len > 0 && g_gl_sdf.prefix_fbo && g_gl_sdf.prev_shapes &&
            shape_count >= g_gl_sdf.prefix_len &&
            memcmp(shapes, g_gl_sdf.prev_shapes, g_gl_sdf.prefix_len * sizeof(MkGlShape)) == 0) {
            /* Fast path: cached static prefix matches bit-for-bit. */
            use_prefix = g_gl_sdf.prefix_len;
        } else if (g_gl_sdf.prefix_len > 0) {
            /* Style/layout/case changed while a prefix was cached: reset and capture full frame
             * so the very next frame caches the complete static prefix of the new style. */
            g_gl_sdf.prefix_len = 0;
            g_gl_sdf.prefix_scale = scale;
            memcpy(g_gl_sdf.prefix_clear, g_gl_sdf.clear_color, sizeof(g_gl_sdf.clear_color));
            gl_save_prev_shapes(shapes, shape_count);
        } else if (g_gl_sdf.prev_shapes && g_gl_sdf.prev_count > 0) {
            size_t common = gl_find_common_prefix(shapes, shape_count, g_gl_sdf.prev_shapes, g_gl_sdf.prev_count);
            if (common >= 8 && gl_ensure_prefix_target(pw, ph)) {
                g_gl_sdf.prefix_scale = scale;
                memcpy(g_gl_sdf.prefix_clear, g_gl_sdf.clear_color, sizeof(g_gl_sdf.clear_color));
                g_gl_sdf.prefix_len = common;
                use_prefix = common;
                need_build_prefix = true;
                gl_save_prev_shapes(shapes, common);
            } else {
                g_gl_sdf.prefix_len = 0;
                gl_save_prev_shapes(shapes, shape_count);
            }
        } else {
            g_gl_sdf.prefix_w = pw;
            g_gl_sdf.prefix_h = ph;
            g_gl_sdf.prefix_scale = scale;
            memcpy(g_gl_sdf.prefix_clear, g_gl_sdf.clear_color, sizeof(g_gl_sdf.clear_color));
            g_gl_sdf.prefix_len = 0;
            gl_save_prev_shapes(shapes, shape_count);
        }
    }

    g_gl.Disable(MK_GL_DEPTH_TEST);
    g_gl.Disable(MK_GL_CULL_FACE);
    g_gl.Disable(MK_GL_SCISSOR_TEST);
    g_gl.Viewport(0, 0, pw, ph);
    g_gl.BindVertexArray(g_gl_sdf.vao);

    if (need_build_prefix && g_gl_sdf.prefix_fbo && use_prefix > 0) {
        g_gl.BindFramebuffer(MK_GL_FRAMEBUFFER, g_gl_sdf.prefix_fbo);
        g_gl.ClearColor(g_gl_sdf.clear_color[0], g_gl_sdf.clear_color[1],
                        g_gl_sdf.clear_color[2], g_gl_sdf.clear_color[3]);
        g_gl.Clear(MK_GL_COLOR_BUFFER_BIT);
        g_gl.Enable(MK_GL_BLEND);
        g_gl.BlendFuncSeparate(MK_GL_SRC_ALPHA, MK_GL_ONE_MINUS_SRC_ALPHA,
                               MK_GL_ONE, MK_GL_ONE_MINUS_SRC_ALPHA);
        gl_sdf_upload_and_draw_runs(shapes, use_prefix, vp0, vp1, vp2);
    }

    g_gl.BindFramebuffer(MK_GL_FRAMEBUFFER, dst_fbo);
    if (use_prefix > 0 && g_gl_sdf.prefix_tex) {
        g_gl.Disable(MK_GL_BLEND);
        g_gl.UseProgram(g_gl_sdf.prog_blit);
        g_gl.ActiveTexture(MK_GL_TEXTURE0);
        g_gl.BindTexture(MK_GL_TEXTURE_2D, g_gl_sdf.prefix_tex);
        g_gl.Uniform1i(g_gl_sdf.loc_tex_blit, 0);
        g_gl.DrawArrays(MK_GL_TRIANGLES, 0, 3);
        g_gl.BindTexture(MK_GL_TEXTURE_2D, 0);
    } else {
        g_gl.ClearColor(g_gl_sdf.clear_color[0], g_gl_sdf.clear_color[1],
                        g_gl_sdf.clear_color[2], g_gl_sdf.clear_color[3]);
        g_gl.Clear(MK_GL_COLOR_BUFFER_BIT);
    }

    size_t rem = (shape_count > use_prefix) ? (shape_count - use_prefix) : 0;
    if (rem > 0 && shapes) {
        g_gl.Enable(MK_GL_BLEND);
        g_gl.BlendFuncSeparate(MK_GL_SRC_ALPHA, MK_GL_ONE_MINUS_SRC_ALPHA,
                               MK_GL_ONE, MK_GL_ONE_MINUS_SRC_ALPHA);
        gl_sdf_upload_and_draw_runs(shapes + use_prefix, rem, vp0, vp1, vp2);
    }

    g_gl.UseProgram(0);
    g_gl.BindVertexArray(0);
    g_gl.BindBuffer(MK_GL_ARRAY_BUFFER, 0);
    g_gl.Enable(MK_GL_BLEND);
}

/* ---- Input mapping ---- */

static int to_rl_mouse(int button) {
    switch (button) {
        case MK_MOUSE_RIGHT: return MOUSE_BUTTON_RIGHT;
        case MK_MOUSE_LEFT:
        default:             return MOUSE_BUTTON_LEFT;
    }
}

static int to_rl_cursor(int cursor) {
    switch (cursor) {
        case MK_CURSOR_RESIZE_NWSE: return MOUSE_CURSOR_RESIZE_NWSE;
        case MK_CURSOR_RESIZE_NESW: return MOUSE_CURSOR_RESIZE_NESW;
        case MK_CURSOR_DEFAULT:
        default:                    return MOUSE_CURSOR_DEFAULT;
    }
}

static int to_rl_key(int key) {
    switch (key) {
        case MK_KEY_NULL:          return KEY_NULL;
        case MK_KEY_SPACE:         return KEY_SPACE;
        case MK_KEY_MINUS:         return KEY_MINUS;
        case MK_KEY_ZERO:          return KEY_ZERO;
        case MK_KEY_ONE:           return KEY_ONE;
        case MK_KEY_TWO:           return KEY_TWO;
        case MK_KEY_THREE:         return KEY_THREE;
        case MK_KEY_EQUAL:         return KEY_EQUAL;
        case MK_KEY_C:             return KEY_C;
        case MK_KEY_D:             return KEY_D;
        case MK_KEY_K:             return KEY_K;
        case MK_KEY_M:             return KEY_M;
        case MK_KEY_P:             return KEY_P;
        case MK_KEY_Q:             return KEY_Q;
        case MK_KEY_R:             return KEY_R;
        case MK_KEY_T:             return KEY_T;
        case MK_KEY_ESCAPE:        return KEY_ESCAPE;
        case MK_KEY_ENTER:         return KEY_ENTER;
        case MK_KEY_F1:            return KEY_F1;
        case MK_KEY_F11:           return KEY_F11;
        case MK_KEY_F12:           return KEY_F12;
        case MK_KEY_KP_1:          return KEY_KP_1;
        case MK_KEY_KP_2:          return KEY_KP_2;
        case MK_KEY_KP_3:          return KEY_KP_3;
        case MK_KEY_KP_SUBTRACT:   return KEY_KP_SUBTRACT;
        case MK_KEY_KP_ADD:        return KEY_KP_ADD;
        case MK_KEY_KP_ENTER:      return KEY_KP_ENTER;
        case MK_KEY_LEFT_SHIFT:    return KEY_LEFT_SHIFT;
        case MK_KEY_LEFT_CONTROL:  return KEY_LEFT_CONTROL;
        case MK_KEY_LEFT_ALT:      return KEY_LEFT_ALT;
        case MK_KEY_LEFT_SUPER:    return KEY_LEFT_SUPER;
        case MK_KEY_RIGHT_SHIFT:   return KEY_RIGHT_SHIFT;
        case MK_KEY_RIGHT_CONTROL: return KEY_RIGHT_CONTROL;
        case MK_KEY_RIGHT_ALT:     return KEY_RIGHT_ALT;
        case MK_KEY_RIGHT_SUPER:   return KEY_RIGHT_SUPER;
        default:                   return key;
    }
}

/* ---- Platform window lifecycle & control ---- */

void mk_win_init(int width, int height, const char *title, unsigned int flags, int target_fps) {
    SetTraceLogLevel(LOG_WARNING);

    unsigned int rl_flags = 0;
    if (flags & MK_WIN_FLAG_HIGHDPI)    rl_flags |= FLAG_WINDOW_HIGHDPI;
    if (flags & MK_WIN_FLAG_MSAA_4X)    rl_flags |= FLAG_MSAA_4X_HINT;
    if (flags & MK_WIN_FLAG_TOPMOST)    rl_flags |= FLAG_WINDOW_TOPMOST;
    if (flags & MK_WIN_FLAG_BORDERLESS) rl_flags |= FLAG_WINDOW_UNDECORATED | FLAG_WINDOW_TRANSPARENT;
    if (flags & MK_WIN_FLAG_HIDDEN)     rl_flags |= FLAG_WINDOW_HIDDEN;
    SetConfigFlags(rl_flags);

#if defined(__linux__)
    if ((flags & MK_WIN_FLAG_HIDDEN) == 0) {
        /* GLFW's X11 backend only finds the diagonal resize cursors through an Xcursor theme, and it looks one
         * up only when XCURSOR_THEME (or the Xcursor.theme resource) names it. Hyprland/XWayland sessions
         * often leave it unset, so SetMouseCursor(MOUSE_CURSOR_RESIZE_NWSE/NESW) fails with GLFW error 65547
         * "Standard cursor shape unavailable". Fall back to the system "default" theme. */
        const char *xcursor_theme = getenv("XCURSOR_THEME");
        if (!xcursor_theme || !*xcursor_theme) {
            setenv("XCURSOR_THEME", "default", 1);
        }
    }
#endif

    InitWindow(width, height, title ? title : "markee");
    if (IsWindowReady()) {
        (void)gl_sdf_init();
    }

#if defined(__linux__)
    if ((flags & MK_WIN_FLAG_HIDDEN) == 0) {
        bool borderless = (flags & MK_WIN_FLAG_BORDERLESS) != 0;
        linux_set_x11_wm_class(borderless);
        if (borderless) {
            if (!linux_hyprland_apply_borderless()) {
                /* XWayland may finish mapping the window a few frames after InitWindow(). */
                g_hypr_borderless_retries = 60;
            } else {
                g_hypr_borderless_retries = 0;
            }
        } else {
            g_hypr_borderless_retries = 0;
        }
    } else {
        g_hypr_borderless_retries = 0;
    }
#endif

    if (target_fps > 0) {
        SetTargetFPS(target_fps);
    }
}

void mk_win_close(void) {
    gl_sdf_shutdown();
    CloseWindow();
}

bool mk_win_should_close(void) {
    return WindowShouldClose();
}

void mk_win_poll_events(void) {
    PollInputEvents();
}

void mk_win_set_size(int width, int height) {
    SetWindowSize(width, height);
}

void mk_win_set_position(int x, int y) {
    SetWindowPosition(x, y);
}

void mk_win_get_size(int *out_w, int *out_h) {
    *out_w = GetScreenWidth();
    *out_h = GetScreenHeight();
}

MkVec2 mk_win_get_position(void) {
    Vector2 p = GetWindowPosition();
    return (MkVec2){p.x, p.y};
}

void mk_win_get_monitor_info(int *out_w, int *out_h, int *out_phys_w_mm) {
    int monitor = GetCurrentMonitor();
    if (out_w) *out_w = GetMonitorWidth(monitor);
    if (out_h) *out_h = GetMonitorHeight(monitor);
    if (out_phys_w_mm) *out_phys_w_mm = GetMonitorPhysicalWidth(monitor);
}

void mk_win_set_topmost(bool enabled) {
    if (enabled) {
        SetWindowState(FLAG_WINDOW_TOPMOST);
    } else {
        ClearWindowState(FLAG_WINDOW_TOPMOST);
    }
}

void mk_win_set_focused(void) {
    if (IsWindowMinimized()) RestoreWindow();
    SetWindowFocused();
}

void mk_win_set_exit_key(int key) {
    SetExitKey(to_rl_key(key));
}

void *mk_win_get_native_handle(void) {
    return GetWindowHandle();
}

uint32_t mk_win_get_window_id(void) {
    return 0;
}

MkVec2 mk_win_mouse_pos(void) {
    Vector2 p = GetMousePosition();
    return (MkVec2){p.x, p.y};
}

bool mk_win_mouse_pressed(int button) {
    return IsMouseButtonPressed(to_rl_mouse(button));
}

bool mk_win_mouse_down(int button) {
    return IsMouseButtonDown(to_rl_mouse(button));
}

bool mk_win_mouse_released(int button) {
    return IsMouseButtonReleased(to_rl_mouse(button));
}

void mk_win_set_cursor(int cursor) {
    SetMouseCursor(to_rl_cursor(cursor));
}

bool mk_win_key_pressed(int key) {
    return IsKeyPressed(to_rl_key(key));
}

bool mk_win_key_down(int key) {
    return IsKeyDown(to_rl_key(key));
}

bool mk_win_has_dropped_files(void) {
    return IsFileDropped();
}

MkDroppedFiles mk_win_load_dropped_files(void) {
    MkDroppedFiles out = {0};
    FilePathList *list = malloc(sizeof(*list));
    if (!list) return out;
    *list = LoadDroppedFiles();
    out.paths = list->paths;
    out.count = list->count;
    out.internal = list;
    return out;
}

void mk_win_unload_dropped_files(MkDroppedFiles *files) {
    if (!files || !files->internal) return;
    FilePathList *list = (FilePathList *)files->internal;
    UnloadDroppedFiles(*list);
    free(list);
    files->paths = NULL;
    files->count = 0;
    files->internal = NULL;
}

double mk_win_get_time(void) {
    return GetTime();
}

float mk_win_get_frame_time(void) {
    return GetFrameTime();
}

void mk_win_begin_frame(void) {
#if defined(__linux__)
    if (g_hypr_borderless_retries > 0) {
        if (linux_hyprland_apply_borderless()) {
            g_hypr_borderless_retries = 0;
        } else {
            g_hypr_borderless_retries--;
        }
    }
#endif
    BeginDrawing();
    if (g_gl_sdf.ready) {
        g_gl_sdf.win_frame_active = true;
        g_gl_sdf.shape_count = 0;
    }
}

void mk_win_end_frame(void) {
    if (g_gl_sdf.ready && g_gl_sdf.win_frame_active) {
        rlDrawRenderBatchActive();
        int lw = GetScreenWidth();
        int lh = GetScreenHeight();
        int pw = GetRenderWidth();
        int ph = GetRenderHeight();
        float scale = (lw > 0 && pw > 0) ? ((float)pw / (float)lw) : 1.0f;
        gl_sdf_render_to_fbo(0, pw, ph, lw, lh, scale);
        g_gl_sdf.win_frame_active = false;
        g_gl_sdf.shape_count = 0;
    }
    EndDrawing();
}

const MkCanvas *mk_win_canvas(void) {
    return g_gl_sdf.ready ? &g_gl_canvas : &g_rl_canvas;
}

bool mk_win_retains_frame(void) {
    return false;
}

bool mk_win_take_surface_dirty(void) {
    return true;
}

/* ---- Offscreen RGBA8 target for Wayland --layer-shell ---- */

struct MkOffscreenTarget {
    RenderTexture2D rt;
};

MkOffscreenTarget *mk_win_offscreen_create(int width, int height) {
    if (width <= 0 || height <= 0) return NULL;
    MkOffscreenTarget *target = calloc(1, sizeof(*target));
    if (!target) return NULL;
    target->rt = LoadRenderTexture(width, height);
    if (target->rt.id == 0) {
        free(target);
        return NULL;
    }
    return target;
}

void mk_win_offscreen_destroy(MkOffscreenTarget *rt) {
    if (!rt) return;
    if (rt->rt.id != 0) {
        UnloadRenderTexture(rt->rt);
    }
    free(rt);
}

const MkCanvas *mk_win_offscreen_begin(MkOffscreenTarget *rt) {
    if (!rt || rt->rt.id == 0) return NULL;
    if (g_gl_sdf.ready) {
        g_gl_sdf.offscreen_active = true;
        g_gl_sdf.win_frame_active = false;
        g_gl_sdf.shape_count = 0;
        return &g_gl_canvas;
    }
    BeginTextureMode(rt->rt);
    /* Keep the target premultiplied: color = src*a + dst*(1-a), alpha = a + dst_a*(1-a). */
    rlSetBlendFactorsSeparate(RL_SRC_ALPHA, RL_ONE_MINUS_SRC_ALPHA, RL_ONE, RL_ONE_MINUS_SRC_ALPHA,
                              RL_FUNC_ADD, RL_FUNC_ADD);
    BeginBlendMode(BLEND_CUSTOM_SEPARATE);
    return &g_rl_canvas;
}

uint8_t *mk_win_offscreen_end_readback(MkOffscreenTarget *rt, int *out_w, int *out_h, bool *out_bottom_up) {
    if (out_w) *out_w = 0;
    if (out_h) *out_h = 0;
    if (out_bottom_up) *out_bottom_up = true;
    if (!rt || rt->rt.id == 0) return NULL;

    int w = rt->rt.texture.width;
    int h = rt->rt.texture.height;

    if (g_gl_sdf.ready && g_gl_sdf.offscreen_active) {
        gl_sdf_render_to_fbo(rt->rt.id, w, h, w, h, 1.0f);
        g_gl_sdf.offscreen_active = false;
        g_gl_sdf.shape_count = 0;

        size_t bytes = (size_t)w * (size_t)h * 4U;
        uint8_t *px = (uint8_t *)MemAlloc((unsigned int)bytes);
        if (px) {
            g_gl.BindFramebuffer(MK_GL_FRAMEBUFFER, rt->rt.id);
            g_gl.PixelStorei(MK_GL_PACK_ALIGNMENT, 4);
            g_gl.ReadPixels(0, 0, w, h, MK_GL_RGBA, MK_GL_UNSIGNED_BYTE, px);
        }
        g_gl.BindFramebuffer(MK_GL_FRAMEBUFFER, 0);
        if (!px) return NULL;
        if (out_w) *out_w = w;
        if (out_h) *out_h = h;
        if (out_bottom_up) *out_bottom_up = true;
        return px;
    }

    EndBlendMode();
    EndTextureMode();

    unsigned char *px = rlReadTexturePixels(rt->rt.texture.id, w, h, rt->rt.texture.format);
    if (!px) return NULL;
    if (out_w) *out_w = w;
    if (out_h) *out_h = h;
    if (out_bottom_up) *out_bottom_up = true;
    return (uint8_t *)px;
}

void mk_win_offscreen_free_pixels(uint8_t *pixels) {
    if (pixels) {
        MemFree(pixels);
    }
}

#ifdef MK_RAYLIB_BENCH
#include <time.h>

#include "renderer.h"

static double bench_monotonic_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

/* Zero-timed-overhead MkCanvas shape counter (used for legacy fallback only). */
typedef struct {
    const MkCanvas *base;
    size_t count;
} MkBenchCountCtx;

static void bench_cnt_clear(void *ctx, MkColor color) {
    MkBenchCountCtx *c = (MkBenchCountCtx *)ctx;
    c->base->clear(c->base->ctx, color);
}
static void bench_cnt_fill_rect(void *ctx, MkRect r, MkColor color) {
    MkBenchCountCtx *c = (MkBenchCountCtx *)ctx;
    c->count++;
    c->base->fill_rect(c->base->ctx, r, color);
}
static void bench_cnt_stroke_rect(void *ctx, MkRect r, float thick, MkColor color) {
    MkBenchCountCtx *c = (MkBenchCountCtx *)ctx;
    c->count++;
    c->base->stroke_rect(c->base->ctx, r, thick, color);
}
static void bench_cnt_fill_rounded_rect(void *ctx, MkRect r, float roundness, int segments, MkColor color) {
    MkBenchCountCtx *c = (MkBenchCountCtx *)ctx;
    c->count++;
    c->base->fill_rounded_rect(c->base->ctx, r, roundness, segments, color);
}
static void bench_cnt_stroke_rounded_rect(void *ctx, MkRect r, float roundness, int segments, float thick, MkColor color) {
    MkBenchCountCtx *c = (MkBenchCountCtx *)ctx;
    c->count++;
    c->base->stroke_rounded_rect(c->base->ctx, r, roundness, segments, thick, color);
}
static void bench_cnt_fill_gradient_h(void *ctx, int x, int y, int w, int h, MkColor left, MkColor right) {
    MkBenchCountCtx *c = (MkBenchCountCtx *)ctx;
    c->count++;
    c->base->fill_gradient_h(c->base->ctx, x, y, w, h, left, right);
}
static void bench_cnt_fill_gradient_v(void *ctx, int x, int y, int w, int h, MkColor top, MkColor bottom) {
    MkBenchCountCtx *c = (MkBenchCountCtx *)ctx;
    c->count++;
    c->base->fill_gradient_v(c->base->ctx, x, y, w, h, top, bottom);
}
static void bench_cnt_fill_circle(void *ctx, float cx, float cy, float radius, MkColor color) {
    MkBenchCountCtx *c = (MkBenchCountCtx *)ctx;
    c->count++;
    c->base->fill_circle(c->base->ctx, cx, cy, radius, color);
}
static void bench_cnt_stroke_circle(void *ctx, float cx, float cy, float radius, MkColor color) {
    MkBenchCountCtx *c = (MkBenchCountCtx *)ctx;
    c->count++;
    c->base->stroke_circle(c->base->ctx, cx, cy, radius, color);
}
static void bench_cnt_fill_ellipse(void *ctx, int cx, int cy, float rx, float ry, MkColor color) {
    MkBenchCountCtx *c = (MkBenchCountCtx *)ctx;
    c->count++;
    c->base->fill_ellipse(c->base->ctx, cx, cy, rx, ry, color);
}
static void bench_cnt_draw_line(void *ctx, float x1, float y1, float x2, float y2, float thick, MkColor color) {
    MkBenchCountCtx *c = (MkBenchCountCtx *)ctx;
    c->count++;
    c->base->draw_line(c->base->ctx, x1, y1, x2, y2, thick, color);
}

typedef struct {
    RenderTexture2D rt;
    MkGLuint timer_q;
    bool timer_ok;
    bool counted;
    size_t shape_count;
} MkBenchRaylibTarget;

bool mk_bench_raylib_is_ready(void);
void *mk_bench_raylib_target_create(int pw, int ph);
void mk_bench_raylib_target_destroy(void *target);
size_t mk_bench_raylib_render_frame(void *target, const MarkeeLayout *L, const uint8_t *led_px,
                                    int scale, double now, double *out_submit_us, double *out_gpu_us);
void mk_bench_raylib_gl_info(char *renderer_buf, size_t rcap, char *version_buf, size_t vcap);

bool mk_bench_raylib_is_ready(void) {
    return IsWindowReady();
}

void *mk_bench_raylib_target_create(int pw, int ph) {
    if (pw <= 0 || ph <= 0 || !IsWindowReady()) return NULL;
    MkBenchRaylibTarget *t = calloc(1, sizeof(*t));
    if (!t) return NULL;
    t->rt = LoadRenderTexture(pw, ph);
    if (t->rt.id == 0) {
        free(t);
        return NULL;
    }
    mk_gl_load_procs();
    if (g_gl.timer_ok && g_gl.GetError) {
        while (g_gl.GetError() != MK_GL_NO_ERROR) {}
        g_gl.GenQueries(1, &t->timer_q);
        if (t->timer_q != 0 && g_gl.GetError() == MK_GL_NO_ERROR) {
            t->timer_ok = true;
        }
    }
    return t;
}

void mk_bench_raylib_target_destroy(void *target) {
    if (!target) return;
    MkBenchRaylibTarget *t = (MkBenchRaylibTarget *)target;
    if (t->timer_q != 0 && g_gl.DeleteQueries) {
        g_gl.DeleteQueries(1, &t->timer_q);
    }
    if (t->rt.id != 0) {
        UnloadRenderTexture(t->rt);
    }
    g_gl_sdf.prefix_len = 0;
    g_gl_sdf.prev_count = 0;
    free(t);
}

size_t mk_bench_raylib_render_frame(void *target, const MarkeeLayout *L, const uint8_t *led_px,
                                    int scale, double now, double *out_submit_us, double *out_gpu_us) {
    MkBenchRaylibTarget *t = (MkBenchRaylibTarget *)target;
    if (!t || t->rt.id == 0 || !L || !led_px) return 0;

    bool use_timer = (out_gpu_us != NULL) && t->timer_ok;

    if (g_gl_sdf.ready) {
        double t0 = bench_monotonic_sec();
        g_gl_sdf.shape_count = 0;
        renderer_draw_canvas(&g_gl_canvas, L, led_px, 100, 1.0f / 60.0f, now);

        if (use_timer) {
            g_gl.BeginQuery(MK_GL_TIME_ELAPSED, t->timer_q);
            if (g_gl.GetError() != MK_GL_NO_ERROR) {
                t->timer_ok = false;
                use_timer = false;
            }
        }

        gl_sdf_render_to_fbo(t->rt.id, t->rt.texture.width, t->rt.texture.height,
                             L->window_w, L->window_h, (float)scale);
        g_gl.BindFramebuffer(MK_GL_FRAMEBUFFER, 0);

        if (use_timer) {
            g_gl.EndQuery(MK_GL_TIME_ELAPSED);
        }

        double t_sub = bench_monotonic_sec();
        if (out_submit_us) *out_submit_us = (t_sub - t0) * 1e6;

        if (g_gl.Finish) g_gl.Finish();

        if (out_gpu_us) {
            if (use_timer) {
                uint64_t ns = 0;
                g_gl.GetQueryObjectui64v(t->timer_q, MK_GL_QUERY_RESULT, &ns);
                if (g_gl.GetError() == MK_GL_NO_ERROR) {
                    *out_gpu_us = (double)ns * 1e-3;
                } else {
                    t->timer_ok = false;
                    *out_gpu_us = 0.0;
                }
            } else {
                *out_gpu_us = 0.0;
            }
        }
        return g_gl_sdf.shape_count;
    }

    /* Legacy Raylib primitive fallback path. */
    bool want_count = (out_submit_us == NULL) || !t->counted;
    MkBenchCountCtx cctx = { .base = &g_rl_canvas, .count = 0 };
    MkCanvas count_canvas = {
        .ctx                 = &cctx,
        .clear               = bench_cnt_clear,
        .fill_rect           = bench_cnt_fill_rect,
        .stroke_rect         = bench_cnt_stroke_rect,
        .fill_rounded_rect   = bench_cnt_fill_rounded_rect,
        .stroke_rounded_rect = bench_cnt_stroke_rounded_rect,
        .fill_gradient_h     = bench_cnt_fill_gradient_h,
        .fill_gradient_v     = bench_cnt_fill_gradient_v,
        .fill_circle         = bench_cnt_fill_circle,
        .stroke_circle       = bench_cnt_stroke_circle,
        .fill_ellipse        = bench_cnt_fill_ellipse,
        .draw_line           = bench_cnt_draw_line,
    };
    const MkCanvas *C = want_count ? &count_canvas : &g_rl_canvas;

    double t0 = bench_monotonic_sec();
    if (use_timer) {
        g_gl.BeginQuery(MK_GL_TIME_ELAPSED, t->timer_q);
        if (g_gl.GetError() != MK_GL_NO_ERROR) {
            t->timer_ok = false;
            use_timer = false;
        }
    }

    BeginTextureMode(t->rt);
    if (scale > 1) {
        rlPushMatrix();
        rlScalef((float)scale, (float)scale, 1.0f);
    }
    renderer_draw_canvas(C, L, led_px, 100, 1.0f / 60.0f, now);
    if (scale > 1) rlPopMatrix();
    EndTextureMode();

    if (use_timer) {
        g_gl.EndQuery(MK_GL_TIME_ELAPSED);
    }

    double t_sub = bench_monotonic_sec();
    if (out_submit_us) *out_submit_us = (t_sub - t0) * 1e6;

    if (g_gl.Finish) g_gl.Finish();

    if (out_gpu_us) {
        if (use_timer) {
            uint64_t ns = 0;
            g_gl.GetQueryObjectui64v(t->timer_q, MK_GL_QUERY_RESULT, &ns);
            if (g_gl.GetError() == MK_GL_NO_ERROR) {
                *out_gpu_us = (double)ns * 1e-3;
            } else {
                t->timer_ok = false;
                *out_gpu_us = 0.0;
            }
        } else {
            *out_gpu_us = 0.0;
        }
    }

    if (want_count) {
        t->shape_count = cctx.count;
        t->counted = true;
    }
    return t->shape_count;
}

static void bench_sanitize_meta(const char *src, char *dst, size_t cap) {
    if (!dst || cap == 0) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t i = 0;
    for (; src[i] != '\0' && i + 1 < cap; i++) {
        char ch = src[i];
        if (ch == ',' || ch == '=' || ch == '\r' || ch == '\n') ch = ' ';
        dst[i] = ch;
    }
    dst[i] = '\0';
}

void mk_bench_raylib_gl_info(char *renderer_buf, size_t rcap, char *version_buf, size_t vcap) {
    mk_gl_load_procs();
    if (!IsWindowReady() || !g_gl.GetString) {
        bench_sanitize_meta("", renderer_buf, rcap);
        bench_sanitize_meta("", version_buf, vcap);
        return;
    }
    const char *r = (const char *)g_gl.GetString(MK_GL_RENDERER);
    const char *v = (const char *)g_gl.GetString(MK_GL_VERSION);
    bench_sanitize_meta(r, renderer_buf, rcap);
    bench_sanitize_meta(v, version_buf, vcap);
}
#endif /* MK_RAYLIB_BENCH */
