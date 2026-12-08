#ifndef MARKEE_CANVAS_SOFT_H
#define MARKEE_CANVAS_SOFT_H

#include <stdbool.h>
#include <stdint.h>

#include "canvas.h"

/* CPU rasterizer behind the MkCanvas vtable, used for GET /frame?rendered=1 (works in --headless).
 * Shapes follow the Metal backend: antialiased rounded shapes, unantialiased flat rects/gradients. */
typedef struct {
    int w, h;
    uint8_t *px;    /* premultiplied RGBA8, row-major */
} MkSoftCanvas;

bool mk_soft_canvas_init(MkSoftCanvas *sc, int w, int h);
MkCanvas mk_soft_canvas(MkSoftCanvas *sc);
/* Converts to straight-alpha RGBA8 and hands the buffer to the caller, who frees it with free(). */
uint8_t *mk_soft_canvas_take_rgba(MkSoftCanvas *sc);
void mk_soft_canvas_free(MkSoftCanvas *sc);

#endif /* MARKEE_CANVAS_SOFT_H */
