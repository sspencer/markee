// Native macOS windowing, input, and Metal (4x MSAA) 2D canvas backend.
// Replaces Raylib/GLFW/OpenGL on macOS with direct AppKit + Metal + CoreAnimation.

#import <Carbon/Carbon.h>
#import <Cocoa/Cocoa.h>
#import <CoreGraphics/CoreGraphics.h>
#import <IOKit/hidsystem/IOLLEvent.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <QuartzCore/QuartzCore.h>

#include <dispatch/dispatch.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "macos_ui.h"
#include "platform_win.h"

#define MK_KEY_TABLE_SIZE 512
#define MK_METAL_FRAMES_IN_FLIGHT 3
#define MK_CIRCLE_SEGS 24
#define MK_PI_F 3.14159265358979323846f

static double monotonic_now(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0.0;
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

/* ---- Forward declarations ---- */

@interface MarkeeDisplayWindow : NSWindow
@end

@interface MarkeeDisplayView : NSView <NSDraggingDestination, NSMenuItemValidation>
@end

@interface MarkeeAppDelegate : NSObject <NSApplicationDelegate>
@end

@interface MarkeeWindowDelegate : NSObject <NSWindowDelegate>
@end

/* ---- Global backend state ---- */

static MarkeeDisplayWindow *gWindow;
static MarkeeDisplayView *gView;
static MarkeeAppDelegate *gAppDelegate;
static MarkeeWindowDelegate *gWindowDelegate;

static BOOL gShouldClose = NO;
static BOOL gBorderless = NO;
static BOOL gSurfaceDirty = YES;
static BOOL gFrameDrawn = NO;
static int gExitKey = MK_KEY_ESCAPE;
static int gTargetFPS = 60;
static double gStartTime = 0.0;
static double gLastFrameTime = 0.0;
static double gNextFrameDeadline = 0.0;
static float gFrameTime = 1.0f / 60.0f;

static int gLogicalW = 0;
static int gLogicalH = 0;
static int gBackingW = 0;
static int gBackingH = 0;
static CGFloat gBackingScale = 1.0;

static bool gKeyDown[MK_KEY_TABLE_SIZE];
static bool gKeyPressed[MK_KEY_TABLE_SIZE];
static bool gMouseDown[2];
static bool gMousePressed[2];
static bool gMouseReleased[2];

static NSCursor *gCursorNWSE;
static NSCursor *gCursorNESW;
static int gCurrentCursor = MK_CURSOR_DEFAULT;

/* ---- Metal 2D batched renderer state ---- */

typedef struct {
    float x;
    float y;
    uint8_t r;
    uint8_t g;
    uint8_t b;
    uint8_t a;
} MkVertex;

static id<MTLDevice> gMTLDevice;
static id<MTLCommandQueue> gMTLQueue;
static id<MTLRenderPipelineState> gMTLPipeline;
static CAMetalLayer *gMetalLayer;
static id<MTLTexture> gMSAATex;
static NSUInteger gSampleCount = 4;

static id<MTLBuffer> gVertBuffers[MK_METAL_FRAMES_IN_FLIGHT];
static size_t gVertCaps[MK_METAL_FRAMES_IN_FLIGHT];
static dispatch_semaphore_t gFrameSem;
static int gFrameSlot = 0;
static BOOL gSlotAcquired = NO;

static MkVertex *gActiveVerts = NULL;
static size_t gActiveVertCount = 0;
static size_t gActiveVertCap = 0;
static MTLClearColor gClearColor;

static float gUnitCos[MK_CIRCLE_SEGS + 1];
static float gUnitSin[MK_CIRCLE_SEGS + 1];
static BOOL gTrigReady = NO;

static void initTrigTable(void) {
    if (gTrigReady) return;
    for (int i = 0; i <= MK_CIRCLE_SEGS; i++) {
        float ang = (2.0f * MK_PI_F * (float)i) / (float)MK_CIRCLE_SEGS;
        gUnitCos[i] = cosf(ang);
        gUnitSin[i] = sinf(ang);
    }
    gTrigReady = YES;
}

static NSString *const kMetalShaderSource =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "struct MkVertex {\n"
     "    packed_float2 pos;\n"
     "    uchar4 col;\n"
     "};\n"
     "struct VOut {\n"
     "    float4 pos [[position]];\n"
     "    float4 col;\n"
     "};\n"
     "vertex VOut mk_vs(const device MkVertex *verts [[buffer(0)]],\n"
     "                  constant float2 &viewport [[buffer(1)]],\n"
     "                  uint vid [[vertex_id]]) {\n"
     "    MkVertex v = verts[vid];\n"
     "    VOut o;\n"
     "    o.pos = float4((v.pos.x / viewport.x) * 2.0 - 1.0,\n"
     "                   1.0 - (v.pos.y / viewport.y) * 2.0,\n"
     "                   0.0, 1.0);\n"
     "    o.col = float4(v.col) * (1.0 / 255.0);\n"
     "    return o;\n"
     "}\n"
     "fragment float4 mk_fs(VOut in [[stage_in]]) {\n"
     "    return in.col;\n"
     "}\n";

static BOOL initMetal(void) {
    initTrigTable();
    gMTLDevice = MTLCreateSystemDefaultDevice();
    if (!gMTLDevice) {
        fprintf(stderr, "markee: failed to create Metal device\n");
        return NO;
    }

    gSampleCount = [gMTLDevice supportsTextureSampleCount:4] ? 4 : 1;
    gMTLQueue = [gMTLDevice newCommandQueue];
    if (!gMTLQueue) return NO;

    NSError *err = nil;
    id<MTLLibrary> lib = [gMTLDevice newLibraryWithSource:kMetalShaderSource options:nil error:&err];
    if (!lib) {
        fprintf(stderr, "markee: Metal shader compile failed: %s\n",
                err ? err.localizedDescription.UTF8String : "unknown");
        return NO;
    }

    id<MTLFunction> vs = [lib newFunctionWithName:@"mk_vs"];
    id<MTLFunction> fs = [lib newFunctionWithName:@"mk_fs"];
    if (!vs || !fs) return NO;

    MTLRenderPipelineDescriptor *desc = [MTLRenderPipelineDescriptor new];
    desc.vertexFunction = vs;
    desc.fragmentFunction = fs;
    desc.rasterSampleCount = gSampleCount;

    MTLRenderPipelineColorAttachmentDescriptor *att = desc.colorAttachments[0];
    att.pixelFormat = MTLPixelFormatBGRA8Unorm;
    att.blendingEnabled = YES;
    // Standard straight-alpha RGB blending + premultiplied output alpha for WindowServer transparency.
    att.rgbBlendOperation = MTLBlendOperationAdd;
    att.sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
    att.destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    att.alphaBlendOperation = MTLBlendOperationAdd;
    att.sourceAlphaBlendFactor = MTLBlendFactorOne;
    att.destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;

    gMTLPipeline = [gMTLDevice newRenderPipelineStateWithDescriptor:desc error:&err];
    if (!gMTLPipeline) {
        fprintf(stderr, "markee: Metal pipeline creation failed: %s\n",
                err ? err.localizedDescription.UTF8String : "unknown");
        return NO;
    }

    gFrameSem = dispatch_semaphore_create(MK_METAL_FRAMES_IN_FLIGHT);
    gFrameSlot = 0;
    gSlotAcquired = NO;
    return YES;
}

static void ensureMetalSurface(void) {
    if (!gWindow || !gMetalLayer || !gMTLDevice || gLogicalW <= 0 || gLogicalH <= 0) return;

    CGFloat scale = gWindow.backingScaleFactor;
    if (scale <= 0.0) scale = 1.0;

    int pw = (int)ceil((double)gLogicalW * (double)scale);
    int ph = (int)ceil((double)gLogicalH * (double)scale);
    if (pw < 1) pw = 1;
    if (ph < 1) ph = 1;

    if (pw == gBackingW && ph == gBackingH && fabs(scale - gBackingScale) < 0.001 &&
        (gSampleCount == 1 || gMSAATex != nil)) {
        return;
    }

    gBackingW = pw;
    gBackingH = ph;
    gBackingScale = scale;

    gMetalLayer.contentsScale = scale;
    gMetalLayer.drawableSize = CGSizeMake((CGFloat)pw, (CGFloat)ph);

    if (gSampleCount > 1) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                      width:(NSUInteger)pw
                                                                                     height:(NSUInteger)ph
                                                                                  mipmapped:NO];
        td.textureType = MTLTextureType2DMultisample;
        td.sampleCount = gSampleCount;
        td.storageMode = MTLStorageModePrivate;
        td.usage = MTLTextureUsageRenderTarget;
        gMSAATex = [gMTLDevice newTextureWithDescriptor:td];
    } else {
        gMSAATex = nil;
    }
    gSurfaceDirty = YES;
}

static void ensureVertCapacity(size_t extra) {
    if (!gMTLDevice) return;
    size_t need = gActiveVertCount + extra;
    if (need <= gActiveVertCap && gActiveVerts) return;

    size_t nextCap = gActiveVertCap ? gActiveVertCap : 131072U;
    while (nextCap < need) {
        nextCap *= 2U;
    }

    id<MTLBuffer> newBuf = [gMTLDevice newBufferWithLength:nextCap * sizeof(MkVertex)
                                                   options:MTLResourceStorageModeShared];
    if (!newBuf) return;

    MkVertex *newPtr = (MkVertex *)newBuf.contents;
    if (gActiveVerts && gActiveVertCount > 0) {
        memcpy(newPtr, gActiveVerts, gActiveVertCount * sizeof(MkVertex));
    }

    gVertBuffers[gFrameSlot] = newBuf;
    gVertCaps[gFrameSlot] = nextCap;
    gActiveVerts = newPtr;
    gActiveVertCap = nextCap;
}

static inline void emitTri(float x0, float y0, MkColor c0,
                           float x1, float y1, MkColor c1,
                           float x2, float y2, MkColor c2) {
    if (gActiveVertCount + 3 > gActiveVertCap) ensureVertCapacity(3);
    if (!gActiveVerts || gActiveVertCount + 3 > gActiveVertCap) return;
    MkVertex *v = &gActiveVerts[gActiveVertCount];
    v[0] = (MkVertex){x0, y0, c0.r, c0.g, c0.b, c0.a};
    v[1] = (MkVertex){x1, y1, c1.r, c1.g, c1.b, c1.a};
    v[2] = (MkVertex){x2, y2, c2.r, c2.g, c2.b, c2.a};
    gActiveVertCount += 3;
}

static inline void emitQuad(float x0, float y0, MkColor c0,
                            float x1, float y1, MkColor c1,
                            float x2, float y2, MkColor c2,
                            float x3, float y3, MkColor c3) {
    if (gActiveVertCount + 6 > gActiveVertCap) ensureVertCapacity(6);
    if (!gActiveVerts || gActiveVertCount + 6 > gActiveVertCap) return;
    MkVertex *v = &gActiveVerts[gActiveVertCount];
    v[0] = (MkVertex){x0, y0, c0.r, c0.g, c0.b, c0.a};
    v[1] = (MkVertex){x1, y1, c1.r, c1.g, c1.b, c1.a};
    v[2] = (MkVertex){x2, y2, c2.r, c2.g, c2.b, c2.a};
    v[3] = (MkVertex){x0, y0, c0.r, c0.g, c0.b, c0.a};
    v[4] = (MkVertex){x2, y2, c2.r, c2.g, c2.b, c2.a};
    v[5] = (MkVertex){x3, y3, c3.r, c3.g, c3.b, c3.a};
    gActiveVertCount += 6;
}

/* ---- Metal MkCanvas implementation ---- */

static float roundedRadiusF(float w, float h, float roundness) {
    if (w <= 0.0f || h <= 0.0f || roundness <= 0.0f) return 0.0f;
    float shortSide = w < h ? w : h;
    float maxR = shortSide * 0.5f;
    float r = roundness * maxR;
    if (r > maxR) r = maxR;
    return r;
}

static void mtl_clear(void *ctx, MkColor color) {
    (void)ctx;
    double a = (double)color.a / 255.0;
    gClearColor = MTLClearColorMake(((double)color.r / 255.0) * a,
                                    ((double)color.g / 255.0) * a,
                                    ((double)color.b / 255.0) * a,
                                    a);
    gActiveVertCount = 0;
}

static void mtl_fill_rect(void *ctx, MkRect r, MkColor color) {
    (void)ctx;
    if (r.w <= 0.0f || r.h <= 0.0f || color.a == 0) return;
    emitQuad(r.x, r.y, color,
             r.x + r.w, r.y, color,
             r.x + r.w, r.y + r.h, color,
             r.x, r.y + r.h, color);
}

static void mtl_stroke_rect(void *ctx, MkRect r, float thick, MkColor color) {
    (void)ctx;
    if (r.w <= 0.0f || r.h <= 0.0f || thick <= 0.0f || color.a == 0) return;
    float t = thick;
    if (t * 2.0f >= r.w || t * 2.0f >= r.h) {
        mtl_fill_rect(ctx, r, color);
        return;
    }
    // Top, bottom, left, right inner borders matching Raylib DrawRectangleLinesEx.
    mtl_fill_rect(ctx, (MkRect){r.x, r.y, r.w, t}, color);
    mtl_fill_rect(ctx, (MkRect){r.x, r.y + r.h - t, r.w, t}, color);
    mtl_fill_rect(ctx, (MkRect){r.x, r.y + t, t, r.h - t * 2.0f}, color);
    mtl_fill_rect(ctx, (MkRect){r.x + r.w - t, r.y + t, t, r.h - t * 2.0f}, color);
}

static void mtl_fill_rounded_rect(void *ctx, MkRect r, float roundness, int segments, MkColor color) {
    (void)ctx;
    if (r.w <= 0.0f || r.h <= 0.0f || color.a == 0) return;
    float rad = roundedRadiusF(r.w, r.h, roundness);
    if (rad <= 0.01f) {
        mtl_fill_rect(ctx, r, color);
        return;
    }
    int seg = segments < 4 ? 4 : (segments > 24 ? 24 : segments);
    float cx = r.x + r.w * 0.5f;
    float cy = r.y + r.h * 0.5f;

    // 4 corner centers: TR, BR, BL, TL in clockwise screen order (Y down).
    float ccx[4] = {r.x + r.w - rad, r.x + r.w - rad, r.x + rad, r.x + rad};
    float ccy[4] = {r.y + rad, r.y + r.h - rad, r.y + r.h - rad, r.y + rad};
    float a0[4]  = {-MK_PI_F * 0.5f, 0.0f, MK_PI_F * 0.5f, MK_PI_F};
    float step   = (MK_PI_F * 0.5f) / (float)seg;

    int totalPts = 4 * (seg + 1);
    ensureVertCapacity((size_t)totalPts * 3U);

    float firstX = 0.0f, firstY = 0.0f;
    float prevX = 0.0f, prevY = 0.0f;
    bool havePrev = false;

    for (int corner = 0; corner < 4; corner++) {
        for (int i = 0; i <= seg; i++) {
            float ang = a0[corner] + step * (float)i;
            float px = ccx[corner] + cosf(ang) * rad;
            float py = ccy[corner] + sinf(ang) * rad;
            if (!havePrev) {
                firstX = px;
                firstY = py;
                havePrev = true;
            } else {
                emitTri(cx, cy, color, prevX, prevY, color, px, py, color);
            }
            prevX = px;
            prevY = py;
        }
    }
    if (havePrev) {
        emitTri(cx, cy, color, prevX, prevY, color, firstX, firstY, color);
    }
}

static void mtl_stroke_rounded_rect(void *ctx, MkRect r, float roundness, int segments, float thick, MkColor color) {
    (void)ctx;
    if (r.w <= 0.0f || r.h <= 0.0f || thick <= 0.0f || color.a == 0) return;
    float rad = roundedRadiusF(r.w, r.h, roundness);
    if (rad <= 0.01f) {
        mtl_stroke_rect(ctx, r, thick, color);
        return;
    }
    if (thick * 2.0f >= r.w || thick * 2.0f >= r.h) {
        mtl_fill_rounded_rect(ctx, r, roundness, segments, color);
        return;
    }

    int seg = segments < 4 ? 4 : (segments > 24 ? 24 : segments);
    float innerRad = rad - thick;
    if (innerRad < 0.0f) innerRad = 0.0f;

    float occx[4] = {r.x + r.w - rad, r.x + r.w - rad, r.x + rad, r.x + rad};
    float occy[4] = {r.y + rad, r.y + r.h - rad, r.y + r.h - rad, r.y + rad};
    float iccx[4] = {r.x + r.w - thick - innerRad, r.x + r.w - thick - innerRad,
                     r.x + thick + innerRad, r.x + thick + innerRad};
    float iccy[4] = {r.y + thick + innerRad, r.y + r.h - thick - innerRad,
                     r.y + r.h - thick - innerRad, r.y + thick + innerRad};
    float a0[4]   = {-MK_PI_F * 0.5f, 0.0f, MK_PI_F * 0.5f, MK_PI_F};
    float step    = (MK_PI_F * 0.5f) / (float)seg;

    int totalSteps = 4 * (seg + 1);
    ensureVertCapacity((size_t)totalSteps * 6U);

    float firstOX = 0.0f, firstOY = 0.0f, firstIX = 0.0f, firstIY = 0.0f;
    float prevOX = 0.0f, prevOY = 0.0f, prevIX = 0.0f, prevIY = 0.0f;
    bool havePrev = false;

    for (int corner = 0; corner < 4; corner++) {
        for (int i = 0; i <= seg; i++) {
            float ang = a0[corner] + step * (float)i;
            float ca = cosf(ang);
            float sa = sinf(ang);
            float ox = occx[corner] + ca * rad;
            float oy = occy[corner] + sa * rad;
            float ix = iccx[corner] + ca * innerRad;
            float iy = iccy[corner] + sa * innerRad;
            if (!havePrev) {
                firstOX = ox; firstOY = oy;
                firstIX = ix; firstIY = iy;
                havePrev = true;
            } else {
                emitQuad(prevOX, prevOY, color, ox, oy, color, ix, iy, color, prevIX, prevIY, color);
            }
            prevOX = ox; prevOY = oy;
            prevIX = ix; prevIY = iy;
        }
    }
    if (havePrev) {
        emitQuad(prevOX, prevOY, color, firstOX, firstOY, color, firstIX, firstIY, color, prevIX, prevIY, color);
    }
}

static void mtl_fill_gradient_h(void *ctx, int x, int y, int w, int h, MkColor left, MkColor right) {
    (void)ctx;
    if (w <= 0 || h <= 0) return;
    float fx = (float)x, fy = (float)y, fw = (float)w, fh = (float)h;
    emitQuad(fx, fy, left,
             fx + fw, fy, right,
             fx + fw, fy + fh, right,
             fx, fy + fh, left);
}

static void mtl_fill_gradient_v(void *ctx, int x, int y, int w, int h, MkColor top, MkColor bottom) {
    (void)ctx;
    if (w <= 0 || h <= 0) return;
    float fx = (float)x, fy = (float)y, fw = (float)w, fh = (float)h;
    emitQuad(fx, fy, top,
             fx + fw, fy, top,
             fx + fw, fy + fh, bottom,
             fx, fy + fh, bottom);
}

static void mtl_fill_circle(void *ctx, float cx, float cy, float radius, MkColor color) {
    (void)ctx;
    if (radius <= 0.0f || color.a == 0) return;
    ensureVertCapacity(MK_CIRCLE_SEGS * 3U);
    float px = cx + gUnitCos[0] * radius;
    float py = cy + gUnitSin[0] * radius;
    for (int i = 1; i <= MK_CIRCLE_SEGS; i++) {
        float nx = cx + gUnitCos[i] * radius;
        float ny = cy + gUnitSin[i] * radius;
        emitTri(cx, cy, color, px, py, color, nx, ny, color);
        px = nx;
        py = ny;
    }
}

static void mtl_stroke_circle(void *ctx, float cx, float cy, float radius, MkColor color) {
    (void)ctx;
    if (radius <= 0.0f || color.a == 0) return;
    float rOut = radius + 0.5f;
    float rIn = radius - 0.5f;
    if (rIn < 0.0f) rIn = 0.0f;
    ensureVertCapacity(MK_CIRCLE_SEGS * 6U);
    float pox = cx + gUnitCos[0] * rOut;
    float poy = cy + gUnitSin[0] * rOut;
    float pix = cx + gUnitCos[0] * rIn;
    float piy = cy + gUnitSin[0] * rIn;
    for (int i = 1; i <= MK_CIRCLE_SEGS; i++) {
        float nox = cx + gUnitCos[i] * rOut;
        float noy = cy + gUnitSin[i] * rOut;
        float nix = cx + gUnitCos[i] * rIn;
        float niy = cy + gUnitSin[i] * rIn;
        emitQuad(pox, poy, color, nox, noy, color, nix, niy, color, pix, piy, color);
        pox = nox; poy = noy;
        pix = nix; piy = niy;
    }
}

static void mtl_fill_ellipse(void *ctx, int cx, int cy, float rx, float ry, MkColor color) {
    (void)ctx;
    if (rx <= 0.0f || ry <= 0.0f || color.a == 0) return;
    float fcx = (float)cx;
    float fcy = (float)cy;
    ensureVertCapacity(MK_CIRCLE_SEGS * 3U);
    float px = fcx + gUnitCos[0] * rx;
    float py = fcy + gUnitSin[0] * ry;
    for (int i = 1; i <= MK_CIRCLE_SEGS; i++) {
        float nx = fcx + gUnitCos[i] * rx;
        float ny = fcy + gUnitSin[i] * ry;
        emitTri(fcx, fcy, color, px, py, color, nx, ny, color);
        px = nx;
        py = ny;
    }
}

static void mtl_draw_line(void *ctx, float x1, float y1, float x2, float y2, float thick, MkColor color) {
    (void)ctx;
    if (thick <= 0.0f || color.a == 0) return;
    float dx = x2 - x1;
    float dy = y2 - y1;
    float len = hypotf(dx, dy);
    if (len <= 1e-6f) return;
    float hw = thick * 0.5f;
    float nx = (-dy / len) * hw;
    float ny = (dx / len) * hw;
    emitQuad(x1 + nx, y1 + ny, color,
             x2 + nx, y2 + ny, color,
             x2 - nx, y2 - ny, color,
             x1 - nx, y1 - ny, color);
}

static const MkCanvas gMetalCanvas = {
    .ctx                 = NULL,
    .clear               = mtl_clear,
    .fill_rect           = mtl_fill_rect,
    .stroke_rect         = mtl_stroke_rect,
    .fill_rounded_rect   = mtl_fill_rounded_rect,
    .stroke_rounded_rect = mtl_stroke_rounded_rect,
    .fill_gradient_h     = mtl_fill_gradient_h,
    .fill_gradient_v     = mtl_fill_gradient_v,
    .fill_circle         = mtl_fill_circle,
    .stroke_circle       = mtl_stroke_circle,
    .fill_ellipse        = mtl_fill_ellipse,
    .draw_line           = mtl_draw_line,
};

/* ---- Coordinate helpers (AppKit bottom-left <-> Markee top-left) ---- */

static CGFloat primaryScreenHeight(void) {
    NSScreen *primary = NSScreen.screens.firstObject ?: NSScreen.mainScreen;
    return primary ? primary.frame.size.height : 0.0;
}

static void clearEdgeInputStates(void) {
    memset(gKeyPressed, 0, sizeof(gKeyPressed));
    memset(gMousePressed, 0, sizeof(gMousePressed));
    memset(gMouseReleased, 0, sizeof(gMouseReleased));
}

/* ---- Diagonal resize cursors (100% public AppKit API) ---- */

static NSCursor *makeDiagonalResizeCursor(BOOL nwse) {
    NSSize sz = NSMakeSize(18.0, 18.0);
    NSImage *img = [NSImage imageWithSize:sz flipped:NO drawingHandler:^BOOL(NSRect rect) {
        (void)rect;
        NSGraphicsContext *gc = NSGraphicsContext.currentContext;
        [gc saveGraphicsState];

        NSAffineTransform *tx = [NSAffineTransform transform];
        [tx translateXBy:9.0 yBy:9.0];
        [tx rotateByDegrees:(nwse ? -45.0 : 45.0)];
        [tx concat];

        NSBezierPath *arrow = [NSBezierPath bezierPath];
        [arrow moveToPoint:NSMakePoint(-8.0, 0.0)];
        [arrow lineToPoint:NSMakePoint(-3.5, 4.0)];
        [arrow lineToPoint:NSMakePoint(-3.5, 1.4)];
        [arrow lineToPoint:NSMakePoint(3.5, 1.4)];
        [arrow lineToPoint:NSMakePoint(3.5, 4.0)];
        [arrow lineToPoint:NSMakePoint(8.0, 0.0)];
        [arrow lineToPoint:NSMakePoint(3.5, -4.0)];
        [arrow lineToPoint:NSMakePoint(3.5, -1.4)];
        [arrow lineToPoint:NSMakePoint(-3.5, -1.4)];
        [arrow lineToPoint:NSMakePoint(-3.5, -4.0)];
        [arrow closePath];

        [NSColor.whiteColor setStroke];
        arrow.lineWidth = 2.2;
        arrow.lineJoinStyle = NSLineJoinStyleRound;
        [arrow stroke];

        [NSColor.blackColor setFill];
        [arrow fill];

        [gc restoreGraphicsState];
        return YES;
    }];
    return [[NSCursor alloc] initWithImage:img hotSpot:NSMakePoint(9.0, 9.0)];
}

/* ---- macOS virtual keycode -> MK_KEY_* mapping ---- */

static int macKeyCodeToMK(unsigned short vk) {
    switch (vk) {
        case kVK_Space:             return MK_KEY_SPACE;
        case kVK_ANSI_Minus:        return MK_KEY_MINUS;
        case kVK_ANSI_Equal:        return MK_KEY_EQUAL;
        case kVK_ANSI_0:            return MK_KEY_ZERO;
        case kVK_ANSI_1:            return MK_KEY_ONE;
        case kVK_ANSI_2:            return MK_KEY_TWO;
        case kVK_ANSI_3:            return MK_KEY_THREE;
        case kVK_ANSI_C:            return MK_KEY_C;
        case kVK_ANSI_D:            return MK_KEY_D;
        case kVK_ANSI_K:            return MK_KEY_K;
        case kVK_ANSI_M:            return MK_KEY_M;
        case kVK_ANSI_P:            return MK_KEY_P;
        case kVK_ANSI_Q:            return MK_KEY_Q;
        case kVK_ANSI_R:            return MK_KEY_R;
        case kVK_ANSI_T:            return MK_KEY_T;
        case kVK_Escape:            return MK_KEY_ESCAPE;
        case kVK_Return:            return MK_KEY_ENTER;
        case kVK_F1:                return MK_KEY_F1;
        case kVK_F11:               return MK_KEY_F11;
        case kVK_F12:               return MK_KEY_F12;
        case kVK_ANSI_Keypad1:      return MK_KEY_KP_1;
        case kVK_ANSI_Keypad2:      return MK_KEY_KP_2;
        case kVK_ANSI_Keypad3:      return MK_KEY_KP_3;
        case kVK_ANSI_KeypadMinus:  return MK_KEY_KP_SUBTRACT;
        case kVK_ANSI_KeypadPlus:   return MK_KEY_KP_ADD;
        case kVK_ANSI_KeypadEnter:  return MK_KEY_KP_ENTER;
        default:                    return -1;
    }
}

static void updateModifierFlag(int key, bool down) {
    if (key < 0 || key >= MK_KEY_TABLE_SIZE) return;
    if (down && !gKeyDown[key]) {
        gKeyPressed[key] = true;
    }
    gKeyDown[key] = down;
}

/* ---- Native Cocoa Window, View, and Delegates ---- */

@implementation MarkeeDisplayWindow
- (BOOL)canBecomeKeyWindow { return YES; }
- (BOOL)canBecomeMainWindow { return YES; }
@end

@implementation MarkeeDisplayView

- (CALayer *)makeBackingLayer {
    CAMetalLayer *layer = [CAMetalLayer layer];
    layer.device = gMTLDevice;
    layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
    layer.framebufferOnly = YES;
    layer.opaque = !gBorderless;
    layer.displaySyncEnabled = YES;
    layer.maximumDrawableCount = MK_METAL_FRAMES_IN_FLIGHT;
    return layer;
}

- (BOOL)isFlipped { return YES; }
- (BOOL)isOpaque { return !gBorderless; }
- (BOOL)acceptsFirstResponder { return YES; }
- (BOOL)acceptsFirstMouse:(NSEvent *)event { (void)event; return YES; }

- (void)mouseDown:(NSEvent *)event {
    (void)event;
    if (!gMouseDown[MK_MOUSE_LEFT]) {
        gMousePressed[MK_MOUSE_LEFT] = true;
    }
    gMouseDown[MK_MOUSE_LEFT] = true;
}

- (void)mouseUp:(NSEvent *)event {
    (void)event;
    gMouseDown[MK_MOUSE_LEFT] = false;
    gMouseReleased[MK_MOUSE_LEFT] = true;
}

- (void)rightMouseDown:(NSEvent *)event {
    (void)event;
    if (!gMouseDown[MK_MOUSE_RIGHT]) {
        gMousePressed[MK_MOUSE_RIGHT] = true;
    }
    gMouseDown[MK_MOUSE_RIGHT] = true;
}

- (void)rightMouseUp:(NSEvent *)event {
    (void)event;
    gMouseDown[MK_MOUSE_RIGHT] = false;
    gMouseReleased[MK_MOUSE_RIGHT] = true;
}

- (void)keyDown:(NSEvent *)event {
    int k = macKeyCodeToMK(event.keyCode);
    if (k >= 0 && k < MK_KEY_TABLE_SIZE) {
        if (!event.isARepeat) {
            gKeyPressed[k] = true;
        }
        gKeyDown[k] = true;
        if (gExitKey != MK_KEY_NULL && k == gExitKey) {
            gShouldClose = YES;
        }
    }
}

- (void)keyUp:(NSEvent *)event {
    int k = macKeyCodeToMK(event.keyCode);
    if (k >= 0 && k < MK_KEY_TABLE_SIZE) {
        gKeyDown[k] = false;
    }
}

- (void)flagsChanged:(NSEvent *)event {
    NSEventModifierFlags f = event.modifierFlags;
    updateModifierFlag(MK_KEY_LEFT_SHIFT,    (f & NX_DEVICELSHIFTKEYMASK) != 0);
    updateModifierFlag(MK_KEY_RIGHT_SHIFT,   (f & NX_DEVICERSHIFTKEYMASK) != 0);
    updateModifierFlag(MK_KEY_LEFT_CONTROL,  (f & NX_DEVICELCTLKEYMASK) != 0);
    updateModifierFlag(MK_KEY_RIGHT_CONTROL, (f & NX_DEVICERCTLKEYMASK) != 0);
    updateModifierFlag(MK_KEY_LEFT_ALT,      (f & NX_DEVICELALTKEYMASK) != 0);
    updateModifierFlag(MK_KEY_RIGHT_ALT,     (f & NX_DEVICERALTKEYMASK) != 0);
    updateModifierFlag(MK_KEY_LEFT_SUPER,    (f & NX_DEVICELCMDKEYMASK) != 0);
    updateModifierFlag(MK_KEY_RIGHT_SUPER,   (f & NX_DEVICERCMDKEYMASK) != 0);
}

- (void)magnifyWithEvent:(NSEvent *)event {
    macos_ui_handle_magnify((__bridge void *)event);
}

- (NSDragOperation)draggingEntered:(id<NSDraggingInfo>)sender {
    return macos_ui_can_accept_pasteboard((__bridge void *)[sender draggingPasteboard])
               ? NSDragOperationCopy
               : NSDragOperationNone;
}

- (BOOL)performDragOperation:(id<NSDraggingInfo>)sender {
    return macos_ui_handle_pasteboard((__bridge void *)[sender draggingPasteboard]) ? YES : NO;
}

- (void)copy:(id)sender {
    (void)sender;
    (void)macos_ui_copy_frame();
}

- (void)paste:(id)sender {
    (void)sender;
    (void)macos_ui_paste_clipboard();
}

- (BOOL)validateMenuItem:(NSMenuItem *)item {
    if (item.action == @selector(copy:)) {
        return macos_ui_can_copy() ? YES : NO;
    }
    if (item.action == @selector(paste:)) {
        return macos_ui_can_accept_pasteboard((__bridge void *)NSPasteboard.generalPasteboard) ? YES : NO;
    }
    return NO;
}

- (BOOL)isAccessibilityElement { return YES; }
- (NSAccessibilityRole)accessibilityRole { return NSAccessibilityStaticTextRole; }
- (NSString *)accessibilityLabel { return @"Markee LED Display"; }
- (id)accessibilityValue {
    char buf[256] = {0};
    macos_ui_get_accessibility_value(buf, sizeof(buf));
    return buf[0] ? @(buf) : @"Blank";
}

@end

@implementation MarkeeWindowDelegate

- (BOOL)windowShouldClose:(NSWindow *)sender {
    (void)sender;
    gShouldClose = YES;
    return NO;
}

- (void)windowDidResignKey:(NSNotification *)note {
    (void)note;
    memset(gKeyDown, 0, sizeof(gKeyDown));
}

- (void)windowDidChangeBackingProperties:(NSNotification *)note {
    (void)note;
    gSurfaceDirty = YES;
}

@end

@implementation MarkeeAppDelegate

- (NSApplicationTerminateReply)applicationShouldTerminate:(NSApplication *)sender {
    (void)sender;
    gShouldClose = YES;
    return NSTerminateCancel;
}

- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication *)sender {
    (void)sender;
    return NO;
}

- (NSMenu *)applicationDockMenu:(NSApplication *)sender {
    (void)sender;
    return (__bridge NSMenu *)macos_ui_dock_menu();
}

- (void)application:(NSApplication *)sender openFiles:(NSArray<NSString *> *)filenames {
    BOOL ok = macos_ui_handle_open_files((__bridge void *)filenames) ? YES : NO;
    [sender replyToOpenOrPrint:ok ? NSApplicationDelegateReplySuccess : NSApplicationDelegateReplyFailure];
}

@end

/* ---- Base macOS menu bar (augmented by macos_ui_install) ---- */

static void buildBaseMenuBar(void) {
    if (NSApp.mainMenu && NSApp.mainMenu.numberOfItems > 0) return;

    NSMenu *bar = [NSMenu new];
    NSString *appName = NSProcessInfo.processInfo.processName ?: @"Markee";

    NSMenuItem *appItem = [[NSMenuItem alloc] initWithTitle:@"" action:NULL keyEquivalent:@""];
    NSMenu *appMenu = [[NSMenu alloc] initWithTitle:appName];
    [appMenu addItemWithTitle:[NSString stringWithFormat:@"About %@", appName]
                       action:@selector(orderFrontStandardAboutPanel:)
                keyEquivalent:@""];
    [appMenu addItem:NSMenuItem.separatorItem];

    NSMenuItem *servicesItem = [[NSMenuItem alloc] initWithTitle:@"Services" action:NULL keyEquivalent:@""];
    NSMenu *servicesMenu = [[NSMenu alloc] initWithTitle:@"Services"];
    servicesItem.submenu = servicesMenu;
    [appMenu addItem:servicesItem];
    NSApp.servicesMenu = servicesMenu;

    [appMenu addItem:NSMenuItem.separatorItem];
    [appMenu addItemWithTitle:[NSString stringWithFormat:@"Hide %@", appName]
                       action:@selector(hide:)
                keyEquivalent:@"h"];
    NSMenuItem *hideOthers = [appMenu addItemWithTitle:@"Hide Others"
                                                action:@selector(hideOtherApplications:)
                                         keyEquivalent:@"h"];
    hideOthers.keyEquivalentModifierMask = NSEventModifierFlagOption | NSEventModifierFlagCommand;
    [appMenu addItemWithTitle:@"Show All" action:@selector(unhideAllApplications:) keyEquivalent:@""];
    [appMenu addItem:NSMenuItem.separatorItem];
    [appMenu addItemWithTitle:[NSString stringWithFormat:@"Quit %@", appName]
                       action:@selector(terminate:)
                keyEquivalent:@"q"];

    appItem.submenu = appMenu;
    [bar addItem:appItem];

    NSMenuItem *winItem = [[NSMenuItem alloc] initWithTitle:@"Window" action:NULL keyEquivalent:@""];
    NSMenu *winMenu = [[NSMenu alloc] initWithTitle:@"Window"];
    [winMenu addItemWithTitle:@"Minimize" action:@selector(performMiniaturize:) keyEquivalent:@"m"];
    [winMenu addItemWithTitle:@"Zoom" action:@selector(performZoom:) keyEquivalent:@""];
    [winMenu addItem:NSMenuItem.separatorItem];
    [winMenu addItemWithTitle:@"Bring All to Front" action:@selector(arrangeInFront:) keyEquivalent:@""];
    winItem.submenu = winMenu;
    [bar addItem:winItem];

    NSApp.mainMenu = bar;
    NSApp.windowsMenu = winMenu;
}

/* ---- Platform window API implementation ---- */

void mk_win_init(int width, int height, const char *title, unsigned int flags, int target_fps) {
    @autoreleasepool {
        gShouldClose = NO;
        gBorderless = (flags & MK_WIN_FLAG_BORDERLESS) != 0;
        gSurfaceDirty = YES;
        gFrameDrawn = NO;
        gSlotAcquired = NO;
        gExitKey = MK_KEY_ESCAPE;
        gTargetFPS = target_fps > 0 ? target_fps : 60;
        gLogicalW = width > 0 ? width : 64;
        gLogicalH = height > 0 ? height : 64;
        gBackingW = 0;
        gBackingH = 0;
        memset(gKeyDown, 0, sizeof(gKeyDown));
        memset(gKeyPressed, 0, sizeof(gKeyPressed));
        memset(gMouseDown, 0, sizeof(gMouseDown));
        memset(gMousePressed, 0, sizeof(gMousePressed));
        memset(gMouseReleased, 0, sizeof(gMouseReleased));

        [NSApplication sharedApplication];

        id uiElem = [NSBundle.mainBundle objectForInfoDictionaryKey:@"LSUIElement"];
        BOOL isAgent = [uiElem isKindOfClass:NSNumber.class] ? [(NSNumber *)uiElem boolValue]
                       : ([uiElem isKindOfClass:NSString.class] && [(NSString *)uiElem boolValue]);
        if (!isAgent) {
            [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
        }

        if (!gAppDelegate) {
            gAppDelegate = [MarkeeAppDelegate new];
        }
        NSApp.delegate = gAppDelegate;
        buildBaseMenuBar();
        [NSApp finishLaunching];

        (void)initMetal();

        NSWindowStyleMask style = gBorderless
                                      ? NSWindowStyleMaskBorderless
                                      : (NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                         NSWindowStyleMaskMiniaturizable);
        NSRect contentRect = NSMakeRect(0.0, 0.0, (CGFloat)gLogicalW, (CGFloat)gLogicalH);

        gWindow = [[MarkeeDisplayWindow alloc] initWithContentRect:contentRect
                                                         styleMask:style
                                                           backing:NSBackingStoreBuffered
                                                             defer:NO];
        gWindow.releasedWhenClosed = NO;
        gWindow.title = title ? @(title) : @"markee";
        gWindow.acceptsMouseMovedEvents = YES;
        gWindow.movableByWindowBackground = NO;

        if (gBorderless) {
            gWindow.opaque = NO;
            gWindow.backgroundColor = NSColor.clearColor;
            gWindow.hasShadow = NO;
        } else {
            gWindow.opaque = YES;
            gWindow.backgroundColor = [NSColor colorWithSRGBRed:26.0 / 255.0
                                                          green:28.0 / 255.0
                                                           blue:33.0 / 255.0
                                                          alpha:1.0];
            gWindow.hasShadow = YES;
        }

        if (flags & MK_WIN_FLAG_TOPMOST) {
            gWindow.level = NSFloatingWindowLevel;
        }

        gView = [[MarkeeDisplayView alloc] initWithFrame:contentRect];
        gView.wantsLayer = YES;
        gMetalLayer = (CAMetalLayer *)gView.layer;
        [gView registerForDraggedTypes:@[
            NSPasteboardTypeFileURL,
            @"com.compuserve.gif",
            NSPasteboardTypePNG,
            NSPasteboardTypeTIFF,
            NSPasteboardTypeString,
        ]];
        gWindow.contentView = gView;
        [gWindow makeFirstResponder:gView];

        if (!gWindowDelegate) {
            gWindowDelegate = [MarkeeWindowDelegate new];
        }
        gWindow.delegate = gWindowDelegate;

        if ((flags & MK_WIN_FLAG_HIDDEN) == 0) {
            [gWindow center];
            [gWindow makeKeyAndOrderFront:nil];
            [NSApp activateIgnoringOtherApps:YES];
        }

        ensureMetalSurface();

        gStartTime = monotonic_now();
        gLastFrameTime = gStartTime;
        gFrameTime = 1.0f / (float)gTargetFPS;
        gNextFrameDeadline = gStartTime + (1.0 / (double)gTargetFPS);
    }
}

void mk_win_close(void) {
    @autoreleasepool {
        if (gSlotAcquired && gFrameSem) {
            dispatch_semaphore_signal(gFrameSem);
            gSlotAcquired = NO;
        }
        // Drain any in-flight GPU work before tearing down Metal objects.
        if (gMTLQueue) {
            id<MTLCommandBuffer> drain = [gMTLQueue commandBuffer];
            if (drain) {
                [drain commit];
                [drain waitUntilCompleted];
            }
        }
        for (int i = 0; i < MK_METAL_FRAMES_IN_FLIGHT; i++) {
            gVertBuffers[i] = nil;
            gVertCaps[i] = 0;
        }
        gActiveVerts = NULL;
        gActiveVertCount = 0;
        gActiveVertCap = 0;
        gMSAATex = nil;
        gMetalLayer = nil;
        gMTLPipeline = nil;
        gMTLQueue = nil;
        gMTLDevice = nil;
        gFrameSem = nil;

        if (gWindow) {
            gWindow.delegate = nil;
            [gWindow orderOut:nil];
            [gWindow close];
            gWindow = nil;
        }
        gView = nil;
        gWindowDelegate = nil;
        gCursorNWSE = nil;
        gCursorNESW = nil;
        gCurrentCursor = MK_CURSOR_DEFAULT;
    }
}

bool mk_win_should_close(void) {
    return gShouldClose ? true : false;
}

static void pumpEventsUntil(NSDate *untilDate) {
    NSDate *limit = untilDate;
    for (;;) {
        NSEvent *ev = [NSApp nextEventMatchingMask:NSEventMaskAny
                                         untilDate:limit
                                            inMode:NSDefaultRunLoopMode
                                           dequeue:YES];
        if (!ev) break;
        [NSApp sendEvent:ev];
        limit = [NSDate distantPast];
    }
    [NSApp updateWindows];
}

void mk_win_poll_events(void) {
    @autoreleasepool {
        clearEdgeInputStates();
        pumpEventsUntil([NSDate distantPast]);
    }
}

void mk_win_set_size(int width, int height) {
    if (!gWindow || width <= 0 || height <= 0) return;
    @autoreleasepool {
        NSRect cr = [gWindow contentRectForFrameRect:gWindow.frame];
        CGFloat topY = NSMaxY(cr);
        cr.size.width = (CGFloat)width;
        cr.size.height = (CGFloat)height;
        cr.origin.y = topY - cr.size.height;
        NSRect fr = [gWindow frameRectForContentRect:cr];
        [gWindow setFrame:fr display:NO];
        gLogicalW = width;
        gLogicalH = height;
        gSurfaceDirty = YES;
    }
}

void mk_win_set_position(int x, int y) {
    if (!gWindow) return;
    @autoreleasepool {
        CGFloat ph = primaryScreenHeight();
        NSRect cr = [gWindow contentRectForFrameRect:gWindow.frame];
        cr.origin.x = (CGFloat)x;
        cr.origin.y = ph - (CGFloat)y - cr.size.height;
        NSRect fr = [gWindow frameRectForContentRect:cr];
        [gWindow setFrameOrigin:fr.origin];
    }
}

MkVec2 mk_win_get_position(void) {
    if (!gWindow) return (MkVec2){0.0f, 0.0f};
    @autoreleasepool {
        CGFloat ph = primaryScreenHeight();
        NSRect cr = [gWindow contentRectForFrameRect:gWindow.frame];
        return (MkVec2){(float)cr.origin.x, (float)(ph - NSMaxY(cr))};
    }
}

void mk_win_get_monitor_info(int *out_w, int *out_h, int *out_phys_w_mm) {
    if (out_w) *out_w = 0;
    if (out_h) *out_h = 0;
    if (out_phys_w_mm) *out_phys_w_mm = 0;
    @autoreleasepool {
        NSScreen *scr = (gWindow && gWindow.screen) ? gWindow.screen
                                                    : (NSScreen.mainScreen ?: NSScreen.screens.firstObject);
        if (!scr) return;
        if (out_w) *out_w = (int)llround(scr.frame.size.width);
        if (out_h) *out_h = (int)llround(scr.frame.size.height);
        if (out_phys_w_mm) {
            NSNumber *num = scr.deviceDescription[@"NSScreenNumber"];
            if ([num isKindOfClass:NSNumber.class]) {
                CGDirectDisplayID did = (CGDirectDisplayID)num.unsignedIntValue;
                CGSize mm = CGDisplayScreenSize(did);
                if (mm.width > 0.0) {
                    *out_phys_w_mm = (int)llround(mm.width);
                }
            }
        }
    }
}

void mk_win_set_topmost(bool enabled) {
    if (!gWindow) return;
    @autoreleasepool {
        gWindow.level = enabled ? NSFloatingWindowLevel : NSNormalWindowLevel;
    }
}

void mk_win_set_focused(void) {
    if (!gWindow) return;
    @autoreleasepool {
        if (gWindow.isMiniaturized) [gWindow deminiaturize:nil];
        [NSApp activateIgnoringOtherApps:YES];
        [gWindow makeKeyAndOrderFront:nil];
    }
}

void mk_win_set_exit_key(int key) {
    gExitKey = key;
}

void *mk_win_get_native_handle(void) {
    return (__bridge void *)gWindow;
}

MkVec2 mk_win_mouse_pos(void) {
    if (!gWindow) return (MkVec2){-1.0f, -1.0f};
    @autoreleasepool {
        NSPoint screenPt = NSEvent.mouseLocation;
        NSRect cr = [gWindow contentRectForFrameRect:gWindow.frame];
        return (MkVec2){(float)(screenPt.x - cr.origin.x), (float)(NSMaxY(cr) - screenPt.y)};
    }
}

bool mk_win_mouse_pressed(int button) {
    return (button == MK_MOUSE_LEFT || button == MK_MOUSE_RIGHT) ? gMousePressed[button] : false;
}

bool mk_win_mouse_down(int button) {
    return (button == MK_MOUSE_LEFT || button == MK_MOUSE_RIGHT) ? gMouseDown[button] : false;
}

bool mk_win_mouse_released(int button) {
    return (button == MK_MOUSE_LEFT || button == MK_MOUSE_RIGHT) ? gMouseReleased[button] : false;
}

void mk_win_set_cursor(int cursor) {
    if (cursor == gCurrentCursor) return;
    gCurrentCursor = cursor;
    @autoreleasepool {
        if (cursor == MK_CURSOR_RESIZE_NWSE) {
            if (!gCursorNWSE) gCursorNWSE = makeDiagonalResizeCursor(YES);
            [gCursorNWSE set];
        } else if (cursor == MK_CURSOR_RESIZE_NESW) {
            if (!gCursorNESW) gCursorNESW = makeDiagonalResizeCursor(NO);
            [gCursorNESW set];
        } else {
            [NSCursor.arrowCursor set];
        }
    }
}

bool mk_win_key_pressed(int key) {
    return (key >= 0 && key < MK_KEY_TABLE_SIZE) ? gKeyPressed[key] : false;
}

bool mk_win_key_down(int key) {
    return (key >= 0 && key < MK_KEY_TABLE_SIZE) ? gKeyDown[key] : false;
}

bool mk_win_has_dropped_files(void) {
    return false;
}

MkDroppedFiles mk_win_load_dropped_files(void) {
    MkDroppedFiles empty = {0};
    return empty;
}

void mk_win_unload_dropped_files(MkDroppedFiles *files) {
    (void)files;
}

double mk_win_get_time(void) {
    return monotonic_now() - gStartTime;
}

float mk_win_get_frame_time(void) {
    return gFrameTime;
}

void mk_win_begin_frame(void) {
    @autoreleasepool {
        ensureMetalSurface();
        if (gFrameSem && !gSlotAcquired) {
            dispatch_semaphore_wait(gFrameSem, DISPATCH_TIME_FOREVER);
            gSlotAcquired = YES;
        }
        gActiveVertCount = 0;
        gActiveVertCap = gVertCaps[gFrameSlot];
        gActiveVerts = gVertBuffers[gFrameSlot] ? (MkVertex *)gVertBuffers[gFrameSlot].contents : NULL;
        gClearColor = MTLClearColorMake(0.0, 0.0, 0.0, 0.0);
        gFrameDrawn = YES;
    }
}

static void submitMetalFrame(void) {
    if (!gMTLPipeline || !gMTLQueue || !gMetalLayer) {
        if (gSlotAcquired && gFrameSem) {
            dispatch_semaphore_signal(gFrameSem);
            gSlotAcquired = NO;
        }
        return;
    }

    id<CAMetalDrawable> drawable = [gMetalLayer nextDrawable];
    if (!drawable) {
        if (gSlotAcquired && gFrameSem) {
            dispatch_semaphore_signal(gFrameSem);
            gSlotAcquired = NO;
        }
        return;
    }

    id<MTLCommandBuffer> cmdBuf = [gMTLQueue commandBuffer];
    if (!cmdBuf) {
        if (gSlotAcquired && gFrameSem) {
            dispatch_semaphore_signal(gFrameSem);
            gSlotAcquired = NO;
        }
        return;
    }

    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    MTLRenderPassColorAttachmentDescriptor *att = pass.colorAttachments[0];
    att.clearColor = gClearColor;
    att.loadAction = MTLLoadActionClear;
    if (gSampleCount > 1 && gMSAATex &&
        gMSAATex.width == drawable.texture.width &&
        gMSAATex.height == drawable.texture.height) {
        att.texture = gMSAATex;
        att.resolveTexture = drawable.texture;
        att.storeAction = MTLStoreActionMultisampleResolve;
    } else {
        att.texture = drawable.texture;
        att.storeAction = MTLStoreActionStore;
    }

    id<MTLRenderCommandEncoder> enc = [cmdBuf renderCommandEncoderWithDescriptor:pass];
    if (enc) {
        if (gActiveVertCount > 0 && gVertBuffers[gFrameSlot] && gLogicalW > 0 && gLogicalH > 0) {
            float viewport[2] = {(float)gLogicalW, (float)gLogicalH};
            [enc setRenderPipelineState:gMTLPipeline];
            [enc setVertexBuffer:gVertBuffers[gFrameSlot] offset:0 atIndex:0];
            [enc setVertexBytes:viewport length:sizeof(viewport) atIndex:1];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle
                    vertexStart:0
                    vertexCount:(NSUInteger)gActiveVertCount];
        }
        [enc endEncoding];
    }

    dispatch_semaphore_t sem = gFrameSem;
    [cmdBuf addCompletedHandler:^(id<MTLCommandBuffer> cb) {
        (void)cb;
        if (sem) dispatch_semaphore_signal(sem);
    }];
    [cmdBuf presentDrawable:drawable];
    [cmdBuf commit];

    gSlotAcquired = NO;
    gFrameSlot = (gFrameSlot + 1) % MK_METAL_FRAMES_IN_FLIGHT;
}

void mk_win_end_frame(void) {
    @autoreleasepool {
        if (gFrameDrawn) {
            submitMetalFrame();
            gFrameDrawn = NO;
        }

        // Clear previous frame's edge states, then hold a phase-locked 60 Hz cadence while pumping AppKit events.
        clearEdgeInputStates();
        double targetPeriod = 1.0 / (double)(gTargetFPS > 0 ? gTargetFPS : 60);
        double now = monotonic_now();
        if (now >= gNextFrameDeadline) {
            pumpEventsUntil([NSDate distantPast]);
            now = monotonic_now();
            if (now - gNextFrameDeadline > targetPeriod * 2.0) {
                gNextFrameDeadline = now + targetPeriod;
            } else {
                gNextFrameDeadline += targetPeriod;
            }
        } else {
            while (!gShouldClose) {
                double rem = gNextFrameDeadline - now;
                if (rem <= 0.0004) break;
                pumpEventsUntil([NSDate dateWithTimeIntervalSinceNow:rem]);
                now = monotonic_now();
            }
            gNextFrameDeadline += targetPeriod;
        }

        double dt = now - gLastFrameTime;
        if (dt < 0.0) dt = 0.0;
        if (dt > 0.25) dt = 0.25;
        gFrameTime = (float)dt;
        gLastFrameTime = now;
    }
}

const MkCanvas *mk_win_canvas(void) {
    return &gMetalCanvas;
}

bool mk_win_retains_frame(void) {
    return true;
}

bool mk_win_take_surface_dirty(void) {
    bool d = gSurfaceDirty ? true : false;
    gSurfaceDirty = NO;
    return d;
}

/* ---- Offscreen target (Wayland --layer-shell is Linux-only) ---- */

MkOffscreenTarget *mk_win_offscreen_create(int width, int height) {
    (void)width;
    (void)height;
    return NULL;
}

void mk_win_offscreen_destroy(MkOffscreenTarget *rt) {
    (void)rt;
}

const MkCanvas *mk_win_offscreen_begin(MkOffscreenTarget *rt) {
    (void)rt;
    return NULL;
}

uint8_t *mk_win_offscreen_end_readback(MkOffscreenTarget *rt, int *out_w, int *out_h, bool *out_bottom_up) {
    (void)rt;
    if (out_w) *out_w = 0;
    if (out_h) *out_h = 0;
    if (out_bottom_up) *out_bottom_up = false;
    return NULL;
}

void mk_win_offscreen_free_pixels(uint8_t *pixels) {
    free(pixels);
}
