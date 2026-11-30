#ifndef PS2RC_GS_RASTER_H
#define PS2RC_GS_RASTER_H

#include <stdint.h>

typedef struct {
    float u, v;
    uint32_t color;
    float x, y, z;
} GsDrawVertex;

typedef struct {
    uint64_t tex0, texa, tex1, clamp, test, scissor, frame, zbuf, alpha;
    unsigned prim;
} GsDrawState;

typedef struct {
    uint32_t *pixels;
    uint16_t *depth;
    unsigned width, height, pitch, gs_side;
} GsRasterTarget;

typedef struct {
    const uint32_t *pixels;
    unsigned width, height, pitch;
} GsRasterTexture;

/* Draw a batch using the same projected vertices as the PSP GE back-end. */
void gs_raster(GsRasterTarget target, GsRasterTexture texture, const GsDrawState *state,
               const GsDrawVertex *vertices, unsigned count);

#endif
