// Native macOS windowing, input, and Metal (SDF-antialiased instanced 2D) canvas backend.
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

/* ---- Metal 2D instanced SDF renderer state ---- */

typedef enum {
    MK_SHAPE_RRECT   = 0, /* filled rounded rect */
    MK_SHAPE_STROKE  = 1, /* inner-stroked rect (radius=0), rounded rect, or circle */
    MK_SHAPE_ELLIPSE = 2, /* filled ellipse with semi-axes (hx, hy) */
    MK_SHAPE_GRAD_H  = 3, /* flat rect (col0==col1) or horizontal gradient rect (col0 left -> col1 right) */
    MK_SHAPE_GRAD_V  = 4, /* vertical gradient rect (col0 top -> col1 bottom) */
    MK_SHAPE_LINE    = 5, /* oriented line segment: center=(cx,cy), half-delta=(hx,hy), half-thick=radius */
    MK_SHAPE_CIRCLE  = 6, /* filled circle: radius=hx=hy (fast length(p) - r SDF) */
} MkShapeKind;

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
} MkShape;

_Static_assert(sizeof(MkShape) == 36, "MkShape layout must match Metal shader struct");

static id<MTLDevice> gMTLDevice;
static id<MTLCommandQueue> gMTLQueue;
static id<MTLRenderPipelineState> gMTLPipeline;
static id<MTLRenderPipelineState> gMTLFlatPipeline;
static id<MTLRenderPipelineState> gMTLCirclePipeline;
static id<MTLRenderPipelineState> gMTLBigCirclePipeline;
static id<MTLRenderPipelineState> gMTLRRectPipeline;
static id<MTLRenderPipelineState> gMTLBlitPipeline;
static MTLRenderPassDescriptor *gMainPassDesc;
static MTLRenderPassDescriptor *gPrefixPassDesc;
static CAMetalLayer *gMetalLayer;

static id<MTLTexture> gPrefixTex;
static int gPrefixW = 0;
static int gPrefixH = 0;
static float gPrefixScale = 0.0f;
static MTLClearColor gPrefixClear;
static size_t gPrefixLen = 0;
static MkShape *gPrevShapes = NULL;
static size_t gPrevShapeCount = 0;
static size_t gPrevShapeCap = 0;
static const void *gLastDstTexPtr = NULL;
static BOOL gLastDstValid = NO;
static id<MTLBuffer> gDirtyShapeBuf;
static size_t gDirtyShapeCap = 0;

static id<MTLBuffer> gShapeBuffers[MK_METAL_FRAMES_IN_FLIGHT];
static size_t gShapeCaps[MK_METAL_FRAMES_IN_FLIGHT];
static dispatch_semaphore_t gFrameSem;
static int gFrameSlot = 0;
static BOOL gSlotAcquired = NO;

static MkShape *gActiveShapes = NULL;
static size_t gActiveShapeCount = 0;
static size_t gActiveShapeCap = 0;
static MTLClearColor gClearColor;

static NSString *const kMetalShaderSource =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "struct MkShape {\n"
     "    packed_float2 center;\n"
     "    packed_float2 half_size;\n"
     "    float radius;\n"
     "    float stroke;\n"
     "    uchar4 col0;\n"
     "    uchar4 col1;\n"
     "    uint kind;\n"
     "};\n"
     "struct VOut {\n"
     "    float4 pos [[position]];\n"
     "    half4 col;\n"
     "    float2 local;\n"
     "    float2 half_size [[flat]];\n"
     "    float radius [[flat]];\n"
     "    float stroke [[flat]];\n"
     "    half half_px [[flat]];\n"
     "    uint kind [[flat]];\n"
     "};\n"
     "static inline float sdRoundedBox(float2 p, float2 b, float r) {\n"
     "    float2 q = abs(p) - (b - r);\n"
     "    return length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - r;\n"
     "}\n"
     "vertex VOut mk_vs(const device MkShape *shapes [[buffer(0)]],\n"
     "                  constant float4 &uniforms [[buffer(1)]],\n"
     "                  uint vid [[vertex_id]],\n"
     "                  uint iid [[instance_id]]) {\n"
     "    MkShape s = shapes[iid];\n"
     "    float2 corner = float2((vid & 1u) ? 1.0 : -1.0, (vid & 2u) ? 1.0 : -1.0);\n"
     "    half4 c0 = half4(s.col0) * half(1.0 / 255.0);\n"
     "    half4 c1 = half4(s.col1) * half(1.0 / 255.0);\n"
     "    VOut o;\n"
     "    float2 pos;\n"
     "    float pad = uniforms.z + 0.25;\n"
     "    if (s.kind == 5u) {\n"
     "        float len = length(float2(s.half_size));\n"
     "        float2 dir = float2(s.half_size) / max(len, 1e-6);\n"
     "        float2 perp = float2(-dir.y, dir.x);\n"
     "        float2 bh = float2(len, s.radius);\n"
     "        float2 loc = corner * (bh + pad);\n"
     "        pos = float2(s.center) + dir * loc.x + perp * loc.y;\n"
     "        o.col = c0;\n"
     "        o.local = loc;\n"
     "        o.half_size = bh;\n"
     "        o.radius = 0.0;\n"
     "        o.stroke = 0.0;\n"
     "        o.kind = 0u;\n"
     "    } else {\n"
     "        float p = (s.kind == 3u || s.kind == 4u) ? 0.0 : pad;\n"
     "        float2 hs = float2(s.half_size);\n"
     "        float2 loc = corner * (hs + p);\n"
     "        pos = float2(s.center) + loc;\n"
     "        if (s.kind == 3u)      o.col = (vid & 1u) ? c1 : c0;\n"
     "        else if (s.kind == 4u) o.col = (vid & 2u) ? c1 : c0;\n"
     "        else                   o.col = c0;\n"
     "        o.local = loc;\n"
     "        o.half_size = hs;\n"
     "        o.radius = s.radius;\n"
     "        o.stroke = s.stroke;\n"
     "        o.kind = s.kind;\n"
     "    }\n"
     "    o.half_px = half(uniforms.z);\n"
     "    o.pos = float4((pos.x / uniforms.x) * 2.0 - 1.0,\n"
     "                   1.0 - (pos.y / uniforms.y) * 2.0,\n"
     "                   0.0, 1.0);\n"
     "    return o;\n"
     "}\n"
     "fragment half4 mk_fs(VOut in [[stage_in]]) {\n"
     "    if (in.kind == 3u || in.kind == 4u) {\n"
     "        return in.col;\n"
     "    }\n"
     "    float d;\n"
     "    if (in.kind == 6u) {\n"
     "        d = length(in.local) - in.radius;\n"
     "    } else if (in.kind == 2u) {\n"
     "        float2 r = max(in.half_size, float2(1e-4));\n"
     "        float2 q = in.local / r;\n"
     "        float k = length(q);\n"
     "        float gk = length(q / r);\n"
     "        d = (k > 1e-4) ? (k * (k - 1.0) / max(gk, 1e-4)) : -min(r.x, r.y);\n"
     "    } else {\n"
     "        d = sdRoundedBox(in.local, in.half_size, in.radius);\n"
     "        if (in.kind == 1u) {\n"
     "            float d_in = sdRoundedBox(in.local,\n"
     "                                      max(in.half_size - in.stroke, 0.0),\n"
     "                                      max(in.radius - in.stroke, 0.0));\n"
     "            d = max(d, -d_in);\n"
     "        }\n"
     "    }\n"
     "    half cov = half(1.0) - smoothstep(-in.half_px, in.half_px, half(d));\n"
     "    return half4(in.col.rgb, in.col.a * cov);\n"
     "}\n"
     "struct BlitVOut { float4 pos [[position]]; };\n"
     "vertex BlitVOut mk_blit_vs(uint vid [[vertex_id]]) {\n"
     "    float2 uv = float2((vid << 1) & 2u, vid & 2u);\n"
     "    BlitVOut o;\n"
     "    o.pos = float4(uv * 2.0 - 1.0, 0.0, 1.0);\n"
     "    return o;\n"
     "}\n"
     "fragment half4 mk_blit_fs(BlitVOut in [[stage_in]], texture2d<half> tex [[texture(0)]]) {\n"
     "    return tex.read(uint2(in.pos.xy));\n"
     "}\n"
     "struct FlatVOut { float4 pos [[position]]; half4 col; };\n"
     "vertex FlatVOut mk_flat_vs(const device MkShape *shapes [[buffer(0)]],\n"
     "                           constant float4 &uniforms [[buffer(1)]],\n"
     "                           uint vid [[vertex_id]],\n"
     "                           uint iid [[instance_id]]) {\n"
     "    MkShape s = shapes[iid];\n"
     "    float2 corner = float2((vid & 1u) ? 1.0 : -1.0, (vid & 2u) ? 1.0 : -1.0);\n"
     "    float2 pos = float2(s.center) + corner * float2(s.half_size);\n"
     "    half4 c0 = half4(s.col0) * half(1.0 / 255.0);\n"
     "    half4 c1 = half4(s.col1) * half(1.0 / 255.0);\n"
     "    FlatVOut o;\n"
     "    o.col = (s.kind == 3u) ? ((vid & 1u) ? c1 : c0) : ((vid & 2u) ? c1 : c0);\n"
     "    o.pos = float4((pos.x / uniforms.x) * 2.0 - 1.0,\n"
     "                   1.0 - (pos.y / uniforms.y) * 2.0,\n"
     "                   0.0, 1.0);\n"
     "    return o;\n"
     "}\n"
     "fragment half4 mk_flat_fs(FlatVOut in [[stage_in]]) {\n"
     "    return in.col;\n"
     "}\n"
     "struct CircleVOut {\n"
     "    float4 pos [[position]];\n"
     "    half4 col [[flat]];\n"
     "    half2 local;\n"
     "    half r_sq [[flat]];\n"
     "    half inv_2r [[flat]];\n"
     "    half half_px [[flat]];\n"
     "};\n"
     "vertex CircleVOut mk_circle_vs(const device MkShape *shapes [[buffer(0)]],\n"
     "                               constant float4 &uniforms [[buffer(1)]],\n"
     "                               uint vid [[vertex_id]],\n"
     "                               uint iid [[instance_id]]) {\n"
     "    MkShape s = shapes[iid];\n"
     "    float r = s.radius;\n"
     "    float pad = uniforms.z + 0.25;\n"
     "    float2 corner = float2((vid & 1u) ? 1.0 : -1.0, (vid & 2u) ? 1.0 : -1.0);\n"
     "    float2 loc = corner * (r + pad);\n"
     "    float2 pos = float2(s.center) + loc;\n"
     "    CircleVOut o;\n"
     "    o.col = half4(s.col0) * half(1.0 / 255.0);\n"
     "    o.local = half2(loc);\n"
     "    o.r_sq = half(r * r);\n"
     "    o.inv_2r = half(0.5 / max(r, 1e-4));\n"
     "    o.half_px = half(uniforms.z);\n"
     "    o.pos = float4((pos.x / uniforms.x) * 2.0 - 1.0,\n"
     "                   1.0 - (pos.y / uniforms.y) * 2.0,\n"
     "                   0.0, 1.0);\n"
     "    return o;\n"
     "}\n"
     "fragment half4 mk_circle_fs(CircleVOut in [[stage_in]]) {\n"
     "    half d = (dot(in.local, in.local) - in.r_sq) * in.inv_2r;\n"
     "    half cov = half(1.0) - smoothstep(-in.half_px, in.half_px, d);\n"
     "    return half4(in.col.rgb, in.col.a * cov);\n"
     "}\n"
     "constant float2 kOctVerts[8] = {\n"
     "    float2( 1.0, -0.41421356), float2( 1.0,  0.41421356),\n"
     "    float2( 0.41421356, -1.0), float2( 0.41421356,  1.0),\n"
     "    float2(-0.41421356, -1.0), float2(-0.41421356,  1.0),\n"
     "    float2(-1.0, -0.41421356), float2(-1.0,  0.41421356)\n"
     "};\n"
     "vertex CircleVOut mk_big_circle_vs(const device MkShape *shapes [[buffer(0)]],\n"
     "                                   constant float4 &uniforms [[buffer(1)]],\n"
     "                                   uint vid [[vertex_id]],\n"
     "                                   uint iid [[instance_id]]) {\n"
     "    MkShape s = shapes[iid];\n"
     "    float r = s.radius;\n"
     "    float pad = uniforms.z + 0.25;\n"
     "    float2 loc = kOctVerts[vid] * (r + pad);\n"
     "    float2 pos = float2(s.center) + loc;\n"
     "    CircleVOut o;\n"
     "    o.col = half4(s.col0) * half(1.0 / 255.0);\n"
     "    o.local = half2(loc);\n"
     "    o.r_sq = half(r * r);\n"
     "    o.inv_2r = half(0.5 / max(r, 1e-4));\n"
     "    o.half_px = half(uniforms.z);\n"
     "    o.pos = float4((pos.x / uniforms.x) * 2.0 - 1.0,\n"
     "                   1.0 - (pos.y / uniforms.y) * 2.0,\n"
     "                   0.0, 1.0);\n"
     "    return o;\n"
     "}\n"
     "struct RRectVOut {\n"
     "    float4 pos [[position]];\n"
     "    half4 col [[flat]];\n"
     "    half2 local;\n"
     "    half2 inner [[flat]];\n"
     "    half radius [[flat]];\n"
     "    half half_px [[flat]];\n"
     "};\n"
     "vertex RRectVOut mk_rrect_vs(const device MkShape *shapes [[buffer(0)]],\n"
     "                             constant float4 &uniforms [[buffer(1)]],\n"
     "                             uint vid [[vertex_id]],\n"
     "                             uint iid [[instance_id]]) {\n"
     "    MkShape s = shapes[iid];\n"
     "    float2 corner = float2((vid & 1u) ? 1.0 : -1.0, (vid & 2u) ? 1.0 : -1.0);\n"
     "    float2 hs = float2(s.half_size);\n"
     "    float pad = uniforms.z + 0.25;\n"
     "    float2 loc = corner * (hs + pad);\n"
     "    float2 pos = float2(s.center) + loc;\n"
     "    RRectVOut o;\n"
     "    o.col = half4(s.col0) * half(1.0 / 255.0);\n"
     "    o.local = half2(loc);\n"
     "    o.inner = half2(hs - s.radius);\n"
     "    o.radius = half(s.radius);\n"
     "    o.half_px = half(uniforms.z);\n"
     "    o.pos = float4((pos.x / uniforms.x) * 2.0 - 1.0,\n"
     "                   1.0 - (pos.y / uniforms.y) * 2.0,\n"
     "                   0.0, 1.0);\n"
     "    return o;\n"
     "}\n"
     "fragment half4 mk_rrect_fs(RRectVOut in [[stage_in]]) {\n"
     "    half2 q = abs(in.local) - in.inner;\n"
     "    half d = length(max(q, half2(0.0h))) + min(max(q.x, q.y), 0.0h) - in.radius;\n"
     "    half cov = 1.0h - smoothstep(-in.half_px, in.half_px, d);\n"
     "    return half4(in.col.rgb, in.col.a * cov);\n"
     "}\n";

static BOOL initMetal(void) {
    gMTLDevice = MTLCreateSystemDefaultDevice();
    if (!gMTLDevice) {
        fprintf(stderr, "markee: failed to create Metal device\n");
        return NO;
    }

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
    desc.rasterSampleCount = 1;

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

    id<MTLFunction> fvs = [lib newFunctionWithName:@"mk_flat_vs"];
    id<MTLFunction> ffs = [lib newFunctionWithName:@"mk_flat_fs"];
    if (fvs && ffs) {
        desc.vertexFunction = fvs;
        desc.fragmentFunction = ffs;
        gMTLFlatPipeline = [gMTLDevice newRenderPipelineStateWithDescriptor:desc error:nil];
    }

    id<MTLFunction> cvs = [lib newFunctionWithName:@"mk_circle_vs"];
    id<MTLFunction> cfs = [lib newFunctionWithName:@"mk_circle_fs"];
    if (cvs && cfs) {
        desc.vertexFunction = cvs;
        desc.fragmentFunction = cfs;
        gMTLCirclePipeline = [gMTLDevice newRenderPipelineStateWithDescriptor:desc error:nil];
    }

    id<MTLFunction> bcvs = [lib newFunctionWithName:@"mk_big_circle_vs"];
    if (bcvs && cfs) {
        desc.vertexFunction = bcvs;
        desc.fragmentFunction = cfs;
        gMTLBigCirclePipeline = [gMTLDevice newRenderPipelineStateWithDescriptor:desc error:nil];
    }

    id<MTLFunction> rvs = [lib newFunctionWithName:@"mk_rrect_vs"];
    id<MTLFunction> rfs = [lib newFunctionWithName:@"mk_rrect_fs"];
    if (rvs && rfs) {
        desc.vertexFunction = rvs;
        desc.fragmentFunction = rfs;
        gMTLRRectPipeline = [gMTLDevice newRenderPipelineStateWithDescriptor:desc error:nil];
    }

    gMainPassDesc = [MTLRenderPassDescriptor renderPassDescriptor];
    gMainPassDesc.colorAttachments[0].storeAction = MTLStoreActionStore;
    gPrefixPassDesc = [MTLRenderPassDescriptor renderPassDescriptor];
    gPrefixPassDesc.colorAttachments[0].loadAction = MTLLoadActionClear;
    gPrefixPassDesc.colorAttachments[0].storeAction = MTLStoreActionStore;

    id<MTLFunction> bvs = [lib newFunctionWithName:@"mk_blit_vs"];
    id<MTLFunction> bfs = [lib newFunctionWithName:@"mk_blit_fs"];
    if (bvs && bfs) {
        MTLRenderPipelineDescriptor *bdesc = [MTLRenderPipelineDescriptor new];
        bdesc.vertexFunction = bvs;
        bdesc.fragmentFunction = bfs;
        bdesc.rasterSampleCount = 1;
        bdesc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        bdesc.colorAttachments[0].blendingEnabled = NO;
        gMTLBlitPipeline = [gMTLDevice newRenderPipelineStateWithDescriptor:bdesc error:nil];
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

    if (pw == gBackingW && ph == gBackingH && fabs(scale - gBackingScale) < 0.001) {
        return;
    }

    gBackingW = pw;
    gBackingH = ph;
    gBackingScale = scale;

    gMetalLayer.contentsScale = scale;
    gMetalLayer.drawableSize = CGSizeMake((CGFloat)pw, (CGFloat)ph);
    gSurfaceDirty = YES;
}

static void ensureShapeCapacity(void) {
    if (!gMTLDevice) return;
    size_t need = gActiveShapeCount + 1U;
    if (need <= gActiveShapeCap && gActiveShapes) return;

    size_t nextCap = gActiveShapeCap ? gActiveShapeCap : 8192U;
    while (nextCap < need) {
        nextCap *= 2U;
    }

    id<MTLBuffer> newBuf = [gMTLDevice newBufferWithLength:nextCap * sizeof(MkShape)
                                                   options:MTLResourceStorageModeShared];
    if (!newBuf) return;

    MkShape *newPtr = (MkShape *)newBuf.contents;
    if (gActiveShapes && gActiveShapeCount > 0) {
        memcpy(newPtr, gActiveShapes, gActiveShapeCount * sizeof(MkShape));
    }

    gShapeBuffers[gFrameSlot] = newBuf;
    gShapeCaps[gFrameSlot] = nextCap;
    gActiveShapes = newPtr;
    gActiveShapeCap = nextCap;
}

static inline void emitShape(float cx, float cy, float hx, float hy,
                             float radius, float stroke,
                             MkColor c0, MkColor c1, MkShapeKind kind) {
    if (gActiveShapeCount + 1 > gActiveShapeCap) ensureShapeCapacity();
    if (!gActiveShapes || gActiveShapeCount + 1 > gActiveShapeCap) return;
    gActiveShapes[gActiveShapeCount++] = (MkShape){
        cx, cy, hx, hy, radius, stroke,
        c0.r, c0.g, c0.b, c0.a,
        c1.r, c1.g, c1.b, c1.a,
        (uint32_t)kind
    };
}

/* ---- Metal MkCanvas implementation ---- */

static float roundedRadiusF(float w, float h, float roundness) {
    if (w <= 0.0f || h <= 0.0f || roundness <= 0.0f) return 0.0f;
    float shortSide = w < h ? w : h;
    float maxR = shortSide * 0.5f;
    float r = roundness * maxR;
    if (r > maxR) r = maxR;
    return r <= 0.01f ? 0.0f : r; /* same plain-rect cutoff as the raylib backend */
}

static void mtl_clear(void *ctx, MkColor color) {
    (void)ctx;
    double a = (double)color.a / 255.0;
    gClearColor = MTLClearColorMake(((double)color.r / 255.0) * a,
                                    ((double)color.g / 255.0) * a,
                                    ((double)color.b / 255.0) * a,
                                    a);
    gActiveShapeCount = 0;
}

/* Flat rects and gradients are deliberately not antialiased: adjacent cells (e.g. CRT scanlines) tile at
 * fractional edges, and per-edge coverage would leave a seam between them. Integer-aligned edges stay exact. */
static void mtl_fill_rect(void *ctx, MkRect r, MkColor color) {
    (void)ctx;
    if (r.w <= 0.0f || r.h <= 0.0f || color.a == 0) return;
    emitShape(r.x + r.w * 0.5f, r.y + r.h * 0.5f, r.w * 0.5f, r.h * 0.5f,
              0.0f, 0.0f, color, color, MK_SHAPE_GRAD_H);
}

static void mtl_stroke_rect(void *ctx, MkRect r, float thick, MkColor color) {
    (void)ctx;
    if (r.w <= 0.0f || r.h <= 0.0f || thick <= 0.0f || color.a == 0) return;
    if (thick * 2.0f >= r.w || thick * 2.0f >= r.h) {
        mtl_fill_rect(ctx, r, color);
        return;
    }
    emitShape(r.x + r.w * 0.5f, r.y + r.h * 0.5f, r.w * 0.5f, r.h * 0.5f,
              0.0f, thick, color, color, MK_SHAPE_STROKE);
}

static void mtl_fill_rounded_rect(void *ctx, MkRect r, float roundness, int segments, MkColor color) {
    (void)ctx;
    (void)segments;
    if (r.w <= 0.0f || r.h <= 0.0f || color.a == 0) return;
    float rad = roundedRadiusF(r.w, r.h, roundness);
    if (rad <= 0.0f) {
        mtl_fill_rect(ctx, r, color);
        return;
    }
    emitShape(r.x + r.w * 0.5f, r.y + r.h * 0.5f, r.w * 0.5f, r.h * 0.5f,
              rad, 0.0f, color, color, MK_SHAPE_RRECT);
}

static void mtl_stroke_rounded_rect(void *ctx, MkRect r, float roundness, int segments, float thick, MkColor color) {
    if (r.w <= 0.0f || r.h <= 0.0f || thick <= 0.0f || color.a == 0) return;
    if (thick * 2.0f >= r.w || thick * 2.0f >= r.h) {
        mtl_fill_rounded_rect(ctx, r, roundness, segments, color);
        return;
    }
    float rad = roundedRadiusF(r.w, r.h, roundness);
    emitShape(r.x + r.w * 0.5f, r.y + r.h * 0.5f, r.w * 0.5f, r.h * 0.5f,
              rad, thick, color, color, MK_SHAPE_STROKE);
}

static void mtl_fill_gradient_h(void *ctx, int x, int y, int w, int h, MkColor left, MkColor right) {
    (void)ctx;
    if (w <= 0 || h <= 0 || (left.a == 0 && right.a == 0)) return;
    float hw = (float)w * 0.5f;
    float hh = (float)h * 0.5f;
    emitShape((float)x + hw, (float)y + hh, hw, hh, 0.0f, 0.0f, left, right, MK_SHAPE_GRAD_H);
}

static void mtl_fill_gradient_v(void *ctx, int x, int y, int w, int h, MkColor top, MkColor bottom) {
    (void)ctx;
    if (w <= 0 || h <= 0 || (top.a == 0 && bottom.a == 0)) return;
    float hw = (float)w * 0.5f;
    float hh = (float)h * 0.5f;
    emitShape((float)x + hw, (float)y + hh, hw, hh, 0.0f, 0.0f, top, bottom, MK_SHAPE_GRAD_V);
}

static void mtl_fill_circle(void *ctx, float cx, float cy, float radius, MkColor color) {
    (void)ctx;
    if (radius <= 0.0f || color.a == 0) return;
    emitShape(cx, cy, radius, radius, radius, 0.0f, color, color, MK_SHAPE_CIRCLE);
}

static void mtl_stroke_circle(void *ctx, float cx, float cy, float radius, MkColor color) {
    (void)ctx;
    if (radius <= 0.0f || color.a == 0) return;
    float rOut = radius + 0.5f;
    if (radius <= 0.5f) {
        emitShape(cx, cy, rOut, rOut, rOut, 0.0f, color, color, MK_SHAPE_RRECT);
        return;
    }
    emitShape(cx, cy, rOut, rOut, rOut, 1.0f, color, color, MK_SHAPE_STROKE);
}

static void mtl_fill_ellipse(void *ctx, int cx, int cy, float rx, float ry, MkColor color) {
    (void)ctx;
    if (rx <= 0.0f || ry <= 0.0f || color.a == 0) return;
    emitShape((float)cx, (float)cy, rx, ry, 0.0f, 0.0f, color, color, MK_SHAPE_ELLIPSE);
}

static void mtl_draw_line(void *ctx, float x1, float y1, float x2, float y2, float thick, MkColor color) {
    (void)ctx;
    if (thick <= 0.0f || color.a == 0) return;
    float dx = x2 - x1;
    float dy = y2 - y1;
    if (dx * dx + dy * dy <= 1e-12f) return;
    float cx = (x1 + x2) * 0.5f;
    float cy = (y1 + y2) * 0.5f;
    float ht = thick * 0.5f;
    if (fabsf(dy) <= 1e-6f) {
        emitShape(cx, cy, fabsf(dx) * 0.5f, ht, 0.0f, 0.0f, color, color, MK_SHAPE_GRAD_H);
        return;
    }
    if (fabsf(dx) <= 1e-6f) {
        emitShape(cx, cy, ht, fabsf(dy) * 0.5f, 0.0f, 0.0f, color, color, MK_SHAPE_GRAD_H);
        return;
    }
    emitShape(cx, cy, dx * 0.5f, dy * 0.5f, ht, 0.0f, color, color, MK_SHAPE_LINE);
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
            gShapeBuffers[i] = nil;
            gShapeCaps[i] = 0;
        }
        gActiveShapes = NULL;
        gActiveShapeCount = 0;
        gActiveShapeCap = 0;
        gPrefixTex = nil;
        gPrefixW = 0;
        gPrefixH = 0;
        gPrefixLen = 0;
        free(gPrevShapes);
        gPrevShapes = NULL;
        gPrevShapeCount = 0;
        gPrevShapeCap = 0;
        gLastDstTexPtr = NULL;
        gLastDstValid = NO;
        gDirtyShapeBuf = nil;
        gDirtyShapeCap = 0;
        gMetalLayer = nil;
        gMTLBlitPipeline = nil;
        gMTLRRectPipeline = nil;
        gMTLBigCirclePipeline = nil;
        gMTLCirclePipeline = nil;
        gMTLFlatPipeline = nil;
        gMTLPipeline = nil;
        gMainPassDesc = nil;
        gPrefixPassDesc = nil;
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

/* shortcut: reports unknown, so the layout never re-centers on macOS; return the content
 * view size if macOS ever needs centering in an OS-resized window. */
void mk_win_get_size(int *out_w, int *out_h) {
    *out_w = 0;
    *out_h = 0;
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

uint32_t mk_win_get_window_id(void) {
    if (!gWindow) return 0u;
    NSInteger num = [gWindow windowNumber];
    return num > 0 ? (uint32_t)num : 0u;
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
        gActiveShapeCount = 0;
        gActiveShapeCap = gShapeCaps[gFrameSlot];
        gActiveShapes = gShapeBuffers[gFrameSlot] ? (MkShape *)gShapeBuffers[gFrameSlot].contents : NULL;
        gClearColor = MTLClearColorMake(0.0, 0.0, 0.0, 0.0);
        gFrameDrawn = YES;
    }
}

static BOOL clearColorEqual(MTLClearColor a, MTLClearColor b) {
    return a.red == b.red && a.green == b.green && a.blue == b.blue && a.alpha == b.alpha;
}

static size_t findCommonPrefix(const MkShape *a, size_t na, const MkShape *b, size_t nb) {
    size_t n = na < nb ? na : nb;
    size_t i = 0;
    while (i < n && memcmp(&a[i], &b[i], sizeof(MkShape)) == 0) {
        i++;
    }
    return i;
}

static inline int shapePipeClass(const MkShape *s) {
    if ((s->kind == MK_SHAPE_GRAD_H || s->kind == MK_SHAPE_GRAD_V) && gMTLFlatPipeline) return 1;
    if (s->kind == MK_SHAPE_CIRCLE && s->radius >= 1.5f && s->radius <= 128.0f) {
        if (s->radius >= 9.0f && gMTLBigCirclePipeline) return 4;
        if (gMTLCirclePipeline) return 2;
    }
    if (s->kind == MK_SHAPE_RRECT && s->hx <= 128.0f && s->hy <= 128.0f && gMTLRRectPipeline) return 3;
    return 0;
}

/* Emit shapes[start .. start+count-1], using specialized pipelines only for long contiguous runs
 * (>= 32 shapes) so interleaved styles never thrash pipeline state or draw calls. */
static void encodeShapeRuns(id<MTLRenderCommandEncoder> enc, id<MTLBuffer> shapeBuf,
                            const MkShape *shapes, size_t start, size_t count,
                            const float uniforms[4]) {
    if (count == 0 || !shapeBuf || !shapes) return;
    [enc setVertexBuffer:shapeBuf offset:0 atIndex:0];
    [enc setVertexBytes:uniforms length:sizeof(float) * 4U atIndex:1];

    size_t i = start;
    size_t end = start + count;
    int activePipe = -1;
    while (i < end) {
        int cls = shapePipeClass(&shapes[i]);
        size_t j = i + 1;
        if (cls != 0) {
            while (j < end && shapePipeClass(&shapes[j]) == cls) j++;
            if (j - i < 32) {
                /* Too short to justify a pipeline switch: fold into a general SDF batch. */
                cls = 0;
            }
        }
        if (cls == 0) {
            /* Extend general batch until we hit a long (>= 32) specialized run. */
            while (j < end) {
                int c2 = shapePipeClass(&shapes[j]);
                if (c2 != 0) {
                    size_t k = j + 1;
                    while (k < end && k - j < 32 && shapePipeClass(&shapes[k]) == c2) k++;
                    if (k - j >= 32) break;
                    j = k;
                } else {
                    j++;
                }
            }
        }
        if (cls != activePipe) {
            id<MTLRenderPipelineState> pso = (cls == 1) ? gMTLFlatPipeline
                                           : (cls == 2) ? gMTLCirclePipeline
                                           : (cls == 3) ? gMTLRRectPipeline
                                           : (cls == 4) ? gMTLBigCirclePipeline
                                                        : gMTLPipeline;
            [enc setRenderPipelineState:pso];
            activePipe = cls;
        }
        NSUInteger vcnt = (cls == 4) ? 8U : 4U;
        [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip
                vertexStart:0
                vertexCount:vcnt
              instanceCount:(NSUInteger)(j - i)
               baseInstance:(NSUInteger)i];
        i = j;
    }
}

static void savePrevShapes(const MkShape *shapes, size_t count) {
    if (count == 0) {
        gPrevShapeCount = 0;
        return;
    }
    if (count > gPrevShapeCap) {
        size_t nextCap = gPrevShapeCap ? gPrevShapeCap : 8192U;
        while (nextCap < count) nextCap *= 2U;
        MkShape *nb = realloc(gPrevShapes, nextCap * sizeof(MkShape));
        if (!nb) return;
        gPrevShapes = nb;
        gPrevShapeCap = nextCap;
    }
    memcpy(gPrevShapes, shapes, count * sizeof(MkShape));
    gPrevShapeCount = count;
}

static inline void shapeBBox(const MkShape *s, float pad,
                             float *minX, float *minY, float *maxX, float *maxY) {
    float ex, ey;
    if (s->kind == MK_SHAPE_LINE) {
        ex = fabsf(s->hx) + s->radius + pad;
        ey = fabsf(s->hy) + s->radius + pad;
    } else {
        float p = (s->kind == MK_SHAPE_GRAD_H || s->kind == MK_SHAPE_GRAD_V) ? 0.0f : pad;
        ex = s->hx + p;
        ey = s->hy + p;
    }
    *minX = s->cx - ex;
    *minY = s->cy - ey;
    *maxX = s->cx + ex;
    *maxY = s->cy + ey;
}

static inline void expandDirtyBox(const MkShape *s, float pad, BOOL *any,
                                  float *dMinX, float *dMinY, float *dMaxX, float *dMaxY) {
    float x0, y0, x1, y1;
    shapeBBox(s, pad, &x0, &y0, &x1, &y1);
    if (!*any) {
        *dMinX = x0; *dMinY = y0; *dMaxX = x1; *dMaxY = y1;
        *any = YES;
    } else {
        if (x0 < *dMinX) *dMinX = x0;
        if (y0 < *dMinY) *dMinY = y0;
        if (x1 > *dMaxX) *dMaxX = x1;
        if (y1 > *dMaxY) *dMaxY = y1;
    }
}

static inline BOOL shapeEq(const MkShape *a, const MkShape *b) {
    return memcmp(a, b, sizeof(MkShape)) == 0;
}

static MkShape *ensureDirtyShapeBuf(size_t need) {
    if (need <= gDirtyShapeCap && gDirtyShapeBuf) {
        return (MkShape *)gDirtyShapeBuf.contents;
    }
    size_t nextCap = gDirtyShapeCap ? gDirtyShapeCap : 256U;
    while (nextCap < need) nextCap *= 2U;
    id<MTLBuffer> nb = [gMTLDevice newBufferWithLength:nextCap * sizeof(MkShape)
                                               options:MTLResourceStorageModeShared];
    if (!nb) return NULL;
    gDirtyShapeBuf = nb;
    gDirtyShapeCap = nextCap;
    return (MkShape *)nb.contents;
}

/* Encode one frame into dstTex, caching any bit-identical leading shape prefix (static enclosure,
 * bevels, unlit LED sockets) in gPrefixTex, and using bit-exact MTLScissorRect incremental updates
 * when dstTex retains the previous frame and only a sub-region of shapes changed. */
static void encodeMetalFrame(id<MTLCommandBuffer> cmdBuf, id<MTLTexture> dstTex,
                             int logicalW, int logicalH, float scale,
                             id<MTLBuffer> shapeBuf, const MkShape *shapes, size_t shapeCount,
                             MTLClearColor clearColor) {
    int pw = (int)dstTex.width;
    int ph = (int)dstTex.height;
    float uniforms[4] = {(float)logicalW, (float)logicalH, 0.5f / scale, 0.0f};
    const void *dstPtr = (__bridge const void *)dstTex;

    BOOL cacheMetaOk = (gMTLBlitPipeline != nil && gPrefixW == pw && gPrefixH == ph &&
                        fabsf(gPrefixScale - scale) < 0.001f && clearColorEqual(gPrefixClear, clearColor));
    if (!cacheMetaOk) {
        gPrefixLen = 0;
        gPrevShapeCount = 0;
        gLastDstValid = NO;
    }

    size_t usePrefix = 0;
    BOOL needBuildPrefix = NO;
    BOOL prefixHit = NO;

    if (gMTLBlitPipeline && shapes && shapeBuf && shapeCount > 0 && logicalW > 0 && logicalH > 0) {
        if (gPrefixLen > 0 && gPrefixTex && gPrevShapes &&
            shapeCount >= gPrefixLen &&
            memcmp(shapes, gPrevShapes, gPrefixLen * sizeof(MkShape)) == 0) {
            /* Fast path: cached static prefix matches bit-for-bit. */
            usePrefix = gPrefixLen;
            prefixHit = YES;
        } else if (gPrevShapes && gPrevShapeCount > 0) {
            size_t common = findCommonPrefix(shapes, shapeCount, gPrevShapes, gPrevShapeCount);
            if (common >= 8) {
                /* Check the texture itself: gPrefixW/H can be stamped without a reallocation. */
                if (!gPrefixTex || (int)gPrefixTex.width != pw || (int)gPrefixTex.height != ph) {
                    MTLTextureDescriptor *td = [MTLTextureDescriptor
                        texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                     width:(NSUInteger)pw
                                                    height:(NSUInteger)ph
                                                 mipmapped:NO];
                    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
                    td.storageMode = MTLStorageModePrivate;
                    gPrefixTex = [gMTLDevice newTextureWithDescriptor:td];
                }
                if (gPrefixTex) {
                    gPrefixW = pw;
                    gPrefixH = ph;
                    gPrefixScale = scale;
                    gPrefixClear = clearColor;
                    gPrefixLen = common;
                    usePrefix = common;
                    needBuildPrefix = YES;
                }
            } else {
                gPrefixLen = 0;
            }
        } else {
            gPrefixW = pw;
            gPrefixH = ph;
            gPrefixScale = scale;
            gPrefixClear = clearColor;
            gPrefixLen = 0;
        }
    }

    /* Bit-exact incremental scissor update when dstTex retains the previous frame and only a
     * small sub-region of dynamic shapes changed (e.g. clock tick, progress bar, single LED). */
    if (prefixHit && gLastDstValid && gLastDstTexPtr == dstPtr && gPrefixTex &&
        gPrevShapes && gPrevShapeCount >= usePrefix) {
        float pad = uniforms[2] + 0.5f;
        BOOL anyDirty = NO;
        float dMinX = 0.0f, dMinY = 0.0f, dMaxX = 0.0f, dMaxY = 0.0f;

        if (shapeCount == gPrevShapeCount) {
            for (size_t i = usePrefix; i < shapeCount; i++) {
                if (!shapeEq(&shapes[i], &gPrevShapes[i])) {
                    expandDirtyBox(&gPrevShapes[i], pad, &anyDirty, &dMinX, &dMinY, &dMaxX, &dMaxY);
                    expandDirtyBox(&shapes[i], pad, &anyDirty, &dMinX, &dMinY, &dMaxX, &dMaxY);
                    gPrevShapes[i] = shapes[i];
                }
            }
        } else {
            /* Linear 2-pointer diff handling 1- or 2-shape insertions/deletions (e.g. LED on/off). */
            size_t a = usePrefix, b = usePrefix;
            while (a < shapeCount && b < gPrevShapeCount) {
                if (shapeEq(&shapes[a], &gPrevShapes[b])) {
                    a++; b++;
                } else if (a + 1 < shapeCount && shapeEq(&shapes[a + 1], &gPrevShapes[b])) {
                    expandDirtyBox(&shapes[a], pad, &anyDirty, &dMinX, &dMinY, &dMaxX, &dMaxY);
                    a++;
                } else if (b + 1 < gPrevShapeCount && shapeEq(&shapes[a], &gPrevShapes[b + 1])) {
                    expandDirtyBox(&gPrevShapes[b], pad, &anyDirty, &dMinX, &dMinY, &dMaxX, &dMaxY);
                    b++;
                } else if (a + 2 < shapeCount && shapeEq(&shapes[a + 2], &gPrevShapes[b])) {
                    expandDirtyBox(&shapes[a], pad, &anyDirty, &dMinX, &dMinY, &dMaxX, &dMaxY);
                    expandDirtyBox(&shapes[a + 1], pad, &anyDirty, &dMinX, &dMinY, &dMaxX, &dMaxY);
                    a += 2;
                } else if (b + 2 < gPrevShapeCount && shapeEq(&shapes[a], &gPrevShapes[b + 2])) {
                    expandDirtyBox(&gPrevShapes[b], pad, &anyDirty, &dMinX, &dMinY, &dMaxX, &dMaxY);
                    expandDirtyBox(&gPrevShapes[b + 1], pad, &anyDirty, &dMinX, &dMinY, &dMaxX, &dMaxY);
                    b += 2;
                } else {
                    expandDirtyBox(&gPrevShapes[b], pad, &anyDirty, &dMinX, &dMinY, &dMaxX, &dMaxY);
                    expandDirtyBox(&shapes[a], pad, &anyDirty, &dMinX, &dMinY, &dMaxX, &dMaxY);
                    a++; b++;
                }
            }
            while (a < shapeCount) {
                expandDirtyBox(&shapes[a++], pad, &anyDirty, &dMinX, &dMinY, &dMaxX, &dMaxY);
            }
            while (b < gPrevShapeCount) {
                expandDirtyBox(&gPrevShapes[b++], pad, &anyDirty, &dMinX, &dMinY, &dMaxX, &dMaxY);
            }
            savePrevShapes(shapes, shapeCount);
        }

        if (!anyDirty) {
            /* Frame is 100% identical to dstTex: zero GPU work needed. */
            return;
        }

        int sx = (int)floorf((dMinX - 1.0f) * scale);
        int sy = (int)floorf((dMinY - 1.0f) * scale);
        int ex = (int)ceilf((dMaxX + 1.0f) * scale);
        int ey = (int)ceilf((dMaxY + 1.0f) * scale);
        if (sx < 0) sx = 0;
        if (sy < 0) sy = 0;
        if (ex > pw) ex = pw;
        if (ey > ph) ey = ph;
        int sw = ex - sx;
        int sh = ey - sy;

        if (sw > 0 && sh > 0 && (size_t)sw * (size_t)sh * 10U < (size_t)pw * (size_t)ph * 4U) {
            float lMinX = (float)sx / scale;
            float lMinY = (float)sy / scale;
            float lMaxX = (float)ex / scale;
            float lMaxY = (float)ey / scale;

            MkShape *dirtyPtr = ensureDirtyShapeBuf(shapeCount - usePrefix);
            if (dirtyPtr) {
                size_t dirtyCount = 0;
                for (size_t i = usePrefix; i < shapeCount; i++) {
                    float bx0, by0, bx1, by1;
                    shapeBBox(&shapes[i], pad, &bx0, &by0, &bx1, &by1);
                    if (bx1 >= lMinX && bx0 <= lMaxX && by1 >= lMinY && by0 <= lMaxY) {
                        dirtyPtr[dirtyCount++] = shapes[i];
                    }
                }

                MTLRenderPassDescriptor *pass = gMainPassDesc ?: [MTLRenderPassDescriptor renderPassDescriptor];
                MTLRenderPassColorAttachmentDescriptor *att = pass.colorAttachments[0];
                att.texture = dstTex;
                att.loadAction = MTLLoadActionLoad;
                att.storeAction = MTLStoreActionStore;

                id<MTLRenderCommandEncoder> enc = [cmdBuf renderCommandEncoderWithDescriptor:pass];
                if (enc) {
                    MTLScissorRect sc = {(NSUInteger)sx, (NSUInteger)sy, (NSUInteger)sw, (NSUInteger)sh};
                    [enc setScissorRect:sc];
                    [enc setRenderPipelineState:gMTLBlitPipeline];
                    [enc setFragmentTexture:gPrefixTex atIndex:0];
                    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                    if (dirtyCount > 0) {
                        encodeShapeRuns(enc, gDirtyShapeBuf, dirtyPtr, 0, dirtyCount, uniforms);
                    }
                    [enc endEncoding];
                }
                att.texture = nil;
                return;
            }
        }
    }

    if (shapes && shapeCount > 0) {
        savePrevShapes(shapes, shapeCount);
    }

    if (needBuildPrefix && gPrefixTex && usePrefix > 0) {
        MTLRenderPassDescriptor *prp = gPrefixPassDesc ?: [MTLRenderPassDescriptor renderPassDescriptor];
        MTLRenderPassColorAttachmentDescriptor *patt = prp.colorAttachments[0];
        patt.clearColor = clearColor;
        patt.loadAction = MTLLoadActionClear;
        patt.texture = gPrefixTex;
        patt.storeAction = MTLStoreActionStore;

        id<MTLRenderCommandEncoder> penc = [cmdBuf renderCommandEncoderWithDescriptor:prp];
        if (penc) {
            encodeShapeRuns(penc, shapeBuf, shapes, 0, usePrefix, uniforms);
            [penc endEncoding];
        }
        patt.texture = nil;
    }

    MTLRenderPassDescriptor *pass = gMainPassDesc ?: [MTLRenderPassDescriptor renderPassDescriptor];
    MTLRenderPassColorAttachmentDescriptor *att = pass.colorAttachments[0];
    att.texture = dstTex;
    att.storeAction = MTLStoreActionStore;
    if (usePrefix > 0 && gPrefixTex) {
        att.loadAction = MTLLoadActionDontCare;
    } else {
        att.clearColor = clearColor;
        att.loadAction = MTLLoadActionClear;
    }

    id<MTLRenderCommandEncoder> enc = [cmdBuf renderCommandEncoderWithDescriptor:pass];
    if (enc) {
        if (usePrefix > 0 && gPrefixTex) {
            [enc setRenderPipelineState:gMTLBlitPipeline];
            [enc setFragmentTexture:gPrefixTex atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        size_t rem = (shapeCount > usePrefix) ? (shapeCount - usePrefix) : 0;
        if (rem > 0 && shapeBuf && logicalW > 0 && logicalH > 0) {
            encodeShapeRuns(enc, shapeBuf, shapes, usePrefix, rem, uniforms);
        }
        [enc endEncoding];
    }
    att.texture = nil;
    gLastDstTexPtr = dstPtr;
    gLastDstValid = YES;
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

    id<MTLCommandBuffer> cmdBuf = [gMTLQueue commandBufferWithUnretainedReferences];
    if (!cmdBuf) {
        if (gSlotAcquired && gFrameSem) {
            dispatch_semaphore_signal(gFrameSem);
            gSlotAcquired = NO;
        }
        return;
    }

    float scale = gBackingScale > 0.0 ? (float)gBackingScale : 1.0f;
    encodeMetalFrame(cmdBuf, drawable.texture, gLogicalW, gLogicalH, scale,
                     gShapeBuffers[gFrameSlot], gActiveShapes, gActiveShapeCount, gClearColor);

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

#ifdef MK_METAL_SELFTEST
#include "canvas_soft.h"
#include "renderer.h"

/* Render one MarkeeLayout frame through Metal at the given backing scale (1 or 2) into a BGRA8 buffer. */
/* Compares a BGRA GPU readback against an RGBA soft render; returns 1 when within tolerance. */
static int selftest_parity_ok(const uint8_t *gpu, const uint8_t *soft, size_t total, const char *label) {
    double sum_diff = 0.0;
    size_t outliers = 0;
    for (size_t i = 0; i < total; i++) {
        const uint8_t *g = &gpu[i * 4];
        const uint8_t *s = &soft[i * 4];
        int dr = abs((int)g[2] - (int)s[0]);
        int dg = abs((int)g[1] - (int)s[1]);
        int db = abs((int)g[0] - (int)s[2]);
        int da = abs((int)g[3] - (int)s[3]);
        int mx = dr > dg ? dr : dg;
        if (db > mx) mx = db;
        if (da > mx) mx = da;
        sum_diff += (double)(dr + dg + db + da) * 0.25;
        if (mx > 16) outliers++;
    }
    double mean_diff = sum_diff / (double)total;
    double outlier_pct = 100.0 * (double)outliers / (double)total;
    if (mean_diff > 2.5 || outlier_pct > 2.0) {
        fprintf(stderr, "[FAIL] Metal vs canvas_soft parity (%s): mean_diff=%.2f outliers=%.2f%%\n",
                label, mean_diff, outlier_pct);
        return 0;
    }
    return 1;
}

static uint8_t *selftest_render_metal_frame(const MarkeeLayout *L, const uint8_t *led_px, int scale,
                                            int *out_w, int *out_h) {
    int pw = L->window_w * scale;
    int ph = L->window_h * scale;
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                  width:(NSUInteger)pw
                                                                                 height:(NSUInteger)ph
                                                                              mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget;
    td.storageMode = MTLStorageModeShared;
    id<MTLTexture> tex = [gMTLDevice newTextureWithDescriptor:td];
    if (!tex) return NULL;

    gActiveShapeCount = 0;
    gActiveShapeCap = gShapeCaps[0];
    gActiveShapes = gShapeBuffers[0] ? (MkShape *)gShapeBuffers[0].contents : NULL;
    gFrameSlot = 0;

    renderer_draw_canvas(&gMetalCanvas, L, led_px, 100, 0.0f, 0.0);

    id<MTLCommandBuffer> cb = [gMTLQueue commandBuffer];
    encodeMetalFrame(cb, tex, L->window_w, L->window_h, (float)scale,
                     gShapeBuffers[0], gActiveShapes, gActiveShapeCount, gClearColor);
    [cb commit];
    [cb waitUntilCompleted];

    uint8_t *px = malloc((size_t)pw * (size_t)ph * 4U);
    if (!px) return NULL;
    [tex getBytes:px bytesPerRow:(NSUInteger)pw * 4U fromRegion:MTLRegionMake2D(0, 0, (NSUInteger)pw, (NSUInteger)ph) mipmapLevel:0];
    if (out_w) *out_w = pw;
    if (out_h) *out_h = ph;
    return px;
}

/* Headless Metal shader & SDF rendering self-test (tests/test_metal.m only; tears down global Metal state). */
int mk_macos_metal_selftest(void) {
    @autoreleasepool {
        if (!MTLCreateSystemDefaultDevice()) {
            printf("[SKIP] Metal SDF shader & offscreen render (no Metal device)\n");
            return 0;
        }
        if (!initMetal()) return 1;

        const int W = 256, H = 64;
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                      width:W height:H mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget;
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> tex = [gMTLDevice newTextureWithDescriptor:td];
        if (!tex) return 1;

        gActiveShapeCount = 0;
        gActiveShapeCap = gShapeCaps[0];
        gActiveShapes = gShapeBuffers[0] ? (MkShape *)gShapeBuffers[0].contents : NULL;
        gFrameSlot = 0;

        const MkCanvas *C = &gMetalCanvas;
        C->clear(NULL, MK_COLOR_BLANK);
        /* 0: circle; 1: stroked circle; 2: 1x edge-on flipdot ellipse (rx=0.6, ry=14);
         * 3: two touching flat rects at fractional x=129.5 (no seam);
         * 4: horizontal & vertical gradients; 5: diagonal line. */
        C->fill_circle(NULL, 24.0f, 32.0f, 12.0f, (MkColor){255, 0, 0, 255});
        C->stroke_circle(NULL, 64.5f, 32.5f, 12.0f, (MkColor){0, 255, 0, 255});
        C->fill_ellipse(NULL, 104, 32, 0.6f, 14.0f, (MkColor){230, 220, 40, 255});
        C->fill_rect(NULL, (MkRect){119.5f, 20.0f, 10.0f, 24.0f}, (MkColor){255, 255, 255, 255});
        C->fill_rect(NULL, (MkRect){129.5f, 20.0f, 10.0f, 24.0f}, (MkColor){255, 255, 255, 255});
        C->fill_gradient_h(NULL, 148, 20, 32, 24, (MkColor){0, 0, 255, 255}, (MkColor){255, 255, 255, 255});
        C->fill_gradient_v(NULL, 188, 16, 20, 32, (MkColor){255, 0, 0, 255}, (MkColor){255, 0, 0, 0});
        C->draw_line(NULL, 220.0f, 16.0f, 244.0f, 48.0f, 3.0f, (MkColor){0, 255, 255, 255});

        id<MTLCommandBuffer> cb = [gMTLQueue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = tex;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = gClearColor;

        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        float uniforms[4] = {(float)W, (float)H, 0.5f, 0.0f}; /* 1x backing scale */
        [enc setRenderPipelineState:gMTLPipeline];
        [enc setVertexBuffer:gShapeBuffers[0] offset:0 atIndex:0];
        [enc setVertexBytes:uniforms length:sizeof(uniforms) atIndex:1];
        [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4 instanceCount:gActiveShapeCount];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];

        uint8_t *px = malloc((size_t)W * (size_t)H * 4U);
        int ok = (px != NULL);
        if (ok) {
            [tex getBytes:px bytesPerRow:(NSUInteger)W * 4U fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
            #define SELFTEST_PX(x, y) (&px[((y) * W + (x)) * 4]) /* BGRA */
            if (!(SELFTEST_PX(24, 32)[2] == 255 && SELFTEST_PX(12, 20)[3] == 0)) {
                fprintf(stderr, "[FAIL] Metal circle\n"); ok = 0;
            }
            if (!(SELFTEST_PX(64, 32)[3] == 0 && SELFTEST_PX(76, 32)[1] == 255)) {
                fprintf(stderr, "[FAIL] Metal stroke_circle\n"); ok = 0;
            }
            if (!(SELFTEST_PX(103, 32)[3] > 120 && SELFTEST_PX(104, 32)[3] > 120 &&
                  SELFTEST_PX(104, 32)[2] > 120 && SELFTEST_PX(100, 32)[3] == 0)) {
                fprintf(stderr, "[FAIL] Metal 1x edge-on flipdot ellipse\n"); ok = 0;
            }
            if (!(SELFTEST_PX(129, 32)[2] == 255 && SELFTEST_PX(130, 32)[2] == 255)) {
                fprintf(stderr, "[FAIL] Metal touching flat rects seam\n"); ok = 0;
            }
            if (!(SELFTEST_PX(149, 32)[0] == 255 && SELFTEST_PX(179, 32)[2] > 230)) {
                fprintf(stderr, "[FAIL] Metal fill_gradient_h\n"); ok = 0;
            }
            if (!(SELFTEST_PX(198, 17)[3] > 230 && SELFTEST_PX(198, 47)[3] < 20)) {
                fprintf(stderr, "[FAIL] Metal fill_gradient_v\n"); ok = 0;
            }
            if (!(SELFTEST_PX(232, 32)[0] == 255 && SELFTEST_PX(232, 32)[1] == 255 && SELFTEST_PX(220, 48)[3] == 0)) {
                fprintf(stderr, "[FAIL] Metal draw_line\n"); ok = 0;
            }
            #undef SELFTEST_PX
            free(px);
        }

        /* Full-frame Metal vs. CPU canvas_soft.c parity across shapes & case themes, plus 2x Retina check. */
        if (ok) {
            const int mw = 24, mh = 8;
            uint8_t led_px[24 * 8 * 3];
            memset(led_px, 0, sizeof(led_px));
            for (int y = 0; y < mh; y++) {
                for (int x = 0; x < mw; x++) {
                    uint8_t *p = &led_px[(y * mw + x) * 3];
                    if (x < 6)       { p[0] = 255; p[1] = 20;  p[2] = 20;  }
                    else if (x < 12) { p[0] = 20;  p[1] = 240; p[2] = 40;  }
                    else if (x < 18) { p[0] = 30;  p[1] = 100; p[2] = 255; }
                    else if ((x + y) % 2 == 0) { p[0] = 255; p[1] = 255; p[2] = 255; }
                }
            }
            const struct { MarkeePixelShape shape; MarkeeCaseTheme theme; const char *name; } cases[] = {
                {MARKEE_PIXEL_SQUARE,  MARKEE_CASE_WHITE,    "square/white"},
                {MARKEE_PIXEL_CIRCLE,  MARKEE_CASE_CHARCOAL, "circle/charcoal"},
                {MARKEE_PIXEL_SMD,     MARKEE_CASE_ORANGE,   "smd/orange"},
                {MARKEE_PIXEL_VFD,     MARKEE_CASE_CHARCOAL, "vfd/charcoal"},
                {MARKEE_PIXEL_CRT,     MARKEE_CASE_RETRO,    "crt/retro"},
                {MARKEE_PIXEL_FLIPDOT, MARKEE_CASE_CHARCOAL, "flipdot/charcoal"},
            };
            for (size_t ci = 0; ci < sizeof(cases) / sizeof(cases[0]) && ok; ci++) {
                MarkeeLayout L = renderer_compute_layout(mw, mh, 1.0f, cases[ci].shape, 110.0f, 0, 0);
                L.case_theme = cases[ci].theme;
                L.borderless = false;
                renderer_apply_borderless_margins(&L);

                /* Render twice on the same texture (frame 1 cold, frame 2 with mutated LEDs including
                 * on/off transitions) so both prefix-cache and MTLScissorRect dirty-rect paths are
                 * parity-checked against canvas_soft. */
                int pw = L.window_w, ph = L.window_h;
                MTLTextureDescriptor *ptd = [MTLTextureDescriptor
                    texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                 width:(NSUInteger)pw
                                                height:(NSUInteger)ph
                                             mipmapped:NO];
                ptd.usage = MTLTextureUsageRenderTarget;
                ptd.storageMode = MTLStorageModeShared;
                id<MTLTexture> ptex = [gMTLDevice newTextureWithDescriptor:ptd];
                for (int pass = 0; pass < 3 && ptex; pass++) {
                    if (pass == 1) { led_px[0] = 0; led_px[1] = 0; led_px[2] = 0; }      /* turn LED off */
                    if (pass == 2) { led_px[0] = 200; led_px[1] = 80; led_px[2] = 240; } /* turn LED on */
                    gActiveShapeCount = 0;
                    gActiveShapeCap = gShapeCaps[0];
                    gActiveShapes = gShapeBuffers[0] ? (MkShape *)gShapeBuffers[0].contents : NULL;
                    gFrameSlot = 0;
                    renderer_draw_canvas(&gMetalCanvas, &L, led_px, 100, 0.0f, 0.0);
                    id<MTLCommandBuffer> pcb = [gMTLQueue commandBufferWithUnretainedReferences];
                    encodeMetalFrame(pcb, ptex, L.window_w, L.window_h, 1.0f,
                                     gShapeBuffers[0], gActiveShapes, gActiveShapeCount, gClearColor);
                    [pcb commit];
                    [pcb waitUntilCompleted];
                }
                uint8_t *gpu = ptex ? malloc((size_t)pw * (size_t)ph * 4U) : NULL;
                if (gpu) {
                    [ptex getBytes:gpu bytesPerRow:(NSUInteger)pw * 4U
                        fromRegion:MTLRegionMake2D(0, 0, (NSUInteger)pw, (NSUInteger)ph)
                       mipmapLevel:0];
                }
                gLastDstTexPtr = NULL;
                gLastDstValid = NO;
                MkSoftCanvas sc;
                if (!gpu || !mk_soft_canvas_init(&sc, L.window_w, L.window_h)) {
                    fprintf(stderr, "[FAIL] Metal parity alloc (%s)\n", cases[ci].name);
                    free(gpu);
                    ok = 0;
                    break;
                }
                MkCanvas soft = mk_soft_canvas(&sc);
                renderer_draw_canvas(&soft, &L, led_px, 100, 0.0f, 0.0);

                if (!selftest_parity_ok(gpu, sc.px, (size_t)L.window_w * (size_t)L.window_h, cases[ci].name)) ok = 0;
                mk_soft_canvas_free(&sc);
                free(gpu);
            }

            /* Resize regression check: warm prefix cache at zoom=1.0, resize to zoom=1.5, render
             * 2 frames so prefix cache rebuilds at the new size, and verify canvas_soft parity. */
            if (ok) {
                MarkeeLayout Lsmall = renderer_compute_layout(mw, mh, 1.0f, MARKEE_PIXEL_CIRCLE, 110.0f, 0, 0);
                Lsmall.case_theme = MARKEE_CASE_CHARCOAL;
                int sw = 0, sh = 0;
                free(selftest_render_metal_frame(&Lsmall, led_px, 1, &sw, &sh));
                free(selftest_render_metal_frame(&Lsmall, led_px, 1, &sw, &sh));

                MarkeeLayout Lbig = renderer_compute_layout(mw, mh, 1.5f, MARKEE_PIXEL_CIRCLE, 110.0f, 0, 0);
                Lbig.case_theme = MARKEE_CASE_CHARCOAL;
                int bw = 0, bh = 0;
                free(selftest_render_metal_frame(&Lbig, led_px, 1, &bw, &bh));
                uint8_t *gpuBig = selftest_render_metal_frame(&Lbig, led_px, 1, &bw, &bh);
                MkSoftCanvas scBig;
                if (!gpuBig || bw != Lbig.window_w || bh != Lbig.window_h ||
                    !mk_soft_canvas_init(&scBig, Lbig.window_w, Lbig.window_h)) {
                    fprintf(stderr, "[FAIL] Metal resize prefix-cache alloc\n");
                    free(gpuBig);
                    ok = 0;
                } else {
                    MkCanvas softBig = mk_soft_canvas(&scBig);
                    renderer_draw_canvas(&softBig, &Lbig, led_px, 100, 0.0f, 0.0);
                    if (!selftest_parity_ok(gpuBig, scBig.px, (size_t)bw * (size_t)bh, "resize prefix-cache")) ok = 0;
                    mk_soft_canvas_free(&scBig);
                    free(gpuBig);
                }
            }

            /* 2x Retina backing scale offscreen render sanity check */
            if (ok) {
                MarkeeLayout L = renderer_compute_layout(mw, mh, 1.0f, MARKEE_PIXEL_CIRCLE, 110.0f, 0, 0);
                L.case_theme = MARKEE_CASE_CHARCOAL;
                int pw2 = 0, ph2 = 0;
                uint8_t *gpu2 = selftest_render_metal_frame(&L, led_px, 2, &pw2, &ph2);
                if (!gpu2 || pw2 != L.window_w * 2 || ph2 != L.window_h * 2) {
                    fprintf(stderr, "[FAIL] Metal 2x Retina offscreen render\n");
                    ok = 0;
                } else {
                    size_t red_lit = 0, green_lit = 0, blue_lit = 0;
                    size_t n2 = (size_t)pw2 * (size_t)ph2;
                    for (size_t i = 0; i < n2; i++) {
                        const uint8_t *g = &gpu2[i * 4]; /* BGRA */
                        if (g[2] > 200 && g[1] < 80 && g[0] < 80) red_lit++;
                        if (g[1] > 190 && g[2] < 80 && g[0] < 80) green_lit++;
                        if (g[0] > 200 && g[2] < 80) blue_lit++;
                    }
                    if (red_lit < 50 || green_lit < 50 || blue_lit < 50) {
                        fprintf(stderr, "[FAIL] Metal 2x Retina LED colors (r=%zu g=%zu b=%zu)\n",
                                red_lit, green_lit, blue_lit);
                        ok = 0;
                    }
                }
                free(gpu2);
            }
        }

        for (int i = 0; i < MK_METAL_FRAMES_IN_FLIGHT; i++) {
            gShapeBuffers[i] = nil;
            gShapeCaps[i] = 0;
        }
        gActiveShapes = NULL;
        gActiveShapeCount = 0;
        gActiveShapeCap = 0;
        gPrefixTex = nil;
        gPrefixW = 0;
        gPrefixH = 0;
        gPrefixLen = 0;
        free(gPrevShapes);
        gPrevShapes = NULL;
        gPrevShapeCount = 0;
        gPrevShapeCap = 0;
        gLastDstTexPtr = NULL;
        gLastDstValid = NO;
        gDirtyShapeBuf = nil;
        gDirtyShapeCap = 0;
        gMTLBlitPipeline = nil;
        gMTLRRectPipeline = nil;
        gMTLBigCirclePipeline = nil;
        gMTLCirclePipeline = nil;
        gMTLFlatPipeline = nil;
        gMTLPipeline = nil;
        gMainPassDesc = nil;
        gPrefixPassDesc = nil;
        gMTLQueue = nil;
        gMTLDevice = nil;
        gFrameSem = nil;

        if (ok) printf("[PASS] Metal SDF shader compilation, offscreen shape rendering, canvas_soft parity & 2x Retina\n");
        return ok ? 0 : 1;
    }
}
#endif /* MK_METAL_SELFTEST */

#ifdef MK_METAL_BENCH
#include "renderer.h"

void *mk_bench_metal_target_create(int pw, int ph) {
    @autoreleasepool {
        if (!gMTLDevice || pw <= 0 || ph <= 0) return NULL;
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                      width:(NSUInteger)pw
                                                                                     height:(NSUInteger)ph
                                                                                  mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget;
        td.storageMode = MTLStorageModePrivate;
        id<MTLTexture> tex = [gMTLDevice newTextureWithDescriptor:td];
        return tex ? (void *)CFBridgingRetain(tex) : NULL;
    }
}

void mk_bench_metal_target_destroy(void *target) {
    if (!target) return;
    if (target == gLastDstTexPtr) {
        gLastDstTexPtr = NULL;
        gLastDstValid = NO;
    }
    @autoreleasepool {
        id<MTLTexture> tex = CFBridgingRelease(target);
        (void)tex;
    }
}

size_t mk_bench_metal_render_frame(void *target, const MarkeeLayout *L, const uint8_t *led_px,
                                   int scale, double now, double *out_submit_us, double *out_gpu_us) {
    @autoreleasepool {
        id<MTLTexture> tex = (__bridge id<MTLTexture>)target;
        if (!tex || !gMTLPipeline || !gMTLQueue || !L) return 0;

        double t0 = monotonic_now();
        gActiveShapeCount = 0;
        gActiveShapeCap = gShapeCaps[0];
        gActiveShapes = gShapeBuffers[0] ? (MkShape *)gShapeBuffers[0].contents : NULL;
        gFrameSlot = 0;

        renderer_draw_canvas(&gMetalCanvas, L, led_px, 100, 1.0f / 60.0f, now);

        id<MTLCommandBuffer> cb = [gMTLQueue commandBufferWithUnretainedReferences];
        encodeMetalFrame(cb, tex, L->window_w, L->window_h, (float)scale,
                         gShapeBuffers[0], gActiveShapes, gActiveShapeCount, gClearColor);
        [cb commit];
        double t_submit = monotonic_now();
        if (out_submit_us) *out_submit_us = (t_submit - t0) * 1e6;
        [cb waitUntilCompleted];
        if (out_gpu_us) {
            double gs = cb.GPUStartTime;
            double ge = cb.GPUEndTime;
            *out_gpu_us = (ge > gs) ? (ge - gs) * 1e6 : 0.0;
        }
        return gActiveShapeCount;
    }
}
#endif /* MK_METAL_BENCH */
