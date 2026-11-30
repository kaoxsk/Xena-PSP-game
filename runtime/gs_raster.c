/* Software drawing used to compare the same GS geometry against the PSP GE. */
#include "gs_raster.h"

#include <math.h>

static float edge(const GsDrawVertex *a, const GsDrawVertex *b, float x, float y)
{
    return (b->x - a->x) * (y - a->y) - (b->y - a->y) * (x - a->x);
}

static int covered(float value, const GsDrawVertex *a, const GsDrawVertex *b)
{
    return value > 0 || (value == 0 && (b->y < a->y || (b->y == a->y && b->x > a->x)));
}

static unsigned interpolate(uint32_t a, uint32_t b, uint32_t c, unsigned shift, float wa, float wb, float wc)
{
    return (unsigned)(((a >> shift) & 255) * wa + ((b >> shift) & 255) * wb + ((c >> shift) & 255) * wc + 0.5f);
}

static int compare_alpha(unsigned test, unsigned alpha, unsigned ref)
{
    switch (test) {
    case 0: return 0;
    case 1: return 1;
    case 2: return alpha < ref;
    case 3: return alpha <= ref;
    case 4: return alpha == ref;
    case 5: return alpha >= ref;
    case 6: return alpha > ref;
    default: return alpha != ref;
    }
}

static int sample_coordinate(float coord, unsigned extent, unsigned mode)
{
    if (mode) {
        if (coord < 0) return 0;
        if (coord >= extent) return extent - 1;
    }
    return (int)floorf(coord) & (extent - 1);
}

static uint32_t sample(GsRasterTexture texture, float u, float v, uint64_t clamp)
{
    if (!isfinite(u) || !isfinite(v) || fabsf(u) > 1e6f || fabsf(v) > 1e6f)
        return 0;
    int x = sample_coordinate(u, texture.width, clamp & 3);
    int y = sample_coordinate(v, texture.height, (clamp >> 2) & 3);
    return texture.pixels[y * texture.pitch + x];
}

static int clip(int value, int min, int max)
{
    if (value < min) return min;
    if (value > max) return max;
    return value;
}

typedef struct {
    int left, top, right, bottom;
} RasterBounds;

static RasterBounds scissor_bounds(GsRasterTarget target, uint64_t scissor)
{
    unsigned side = target.gs_side;
    unsigned min_x = scissor & 2047, max_x = ((scissor >> 16) & 2047) + 1;
    unsigned min_y = (scissor >> 32) & 2047, max_y = ((scissor >> 48) & 2047) + 1;
    int left = clip(min_x * target.width / side, 0, target.width);
    int right = clip((max_x * target.width + side - 1) / side, 0, target.width);
    int top = clip(min_y * target.height / side, 0, target.height);
    int bottom = clip((max_y * target.height + side - 1) / side, 0, target.height);
    return (RasterBounds){left, top, right, bottom};
}

static void triangle(GsRasterTarget target, GsRasterTexture texture, const GsDrawState *state, RasterBounds bounds,
                     const GsDrawVertex *a, const GsDrawVertex *b, const GsDrawVertex *c)
{
    float area = edge(a, b, c->x, c->y);
    if (area < 0) {
        const GsDrawVertex *tmp = b;
        b = c;
        c = tmp;
        area = -area;
    }
    if (area == 0)
        return;
    float inv = 1.f / area;
    int x0 = clip((int)floorf(fminf(a->x, fminf(b->x, c->x))), bounds.left, bounds.right);
    int x1 = clip((int)ceilf(fmaxf(a->x, fmaxf(b->x, c->x))), bounds.left, bounds.right);
    int y0 = clip((int)floorf(fminf(a->y, fminf(b->y, c->y))), bounds.top, bounds.bottom);
    int y1 = clip((int)ceilf(fmaxf(a->y, fmaxf(b->y, c->y))), bounds.top, bounds.bottom);
    int textured = (state->prim & 16) != 0;
    int replace = ((state->tex0 >> 35) & 3) == 1;
    int texture_alpha = (state->tex0 >> 34) & 1;
    uint32_t mask = state->frame >> 32;
    unsigned ztest = (state->test >> 16) & 1 ? (state->test >> 17) & 3 : 1;
    unsigned atest = (state->test & 1) ? (state->test >> 1) & 7 : 1;
    unsigned aref = (state->test >> 4) & 255;
    aref = aref < 128 ? 2 * aref : 255;
    int write_depth = !((state->zbuf >> 32) & 1);

    for (int y = y0; y < y1; y++) {
        for (int x = x0; x < x1; x++) {
            float wa = edge(b, c, x + 0.5f, y + 0.5f);
            float wb = edge(c, a, x + 0.5f, y + 0.5f);
            float wc = edge(a, b, x + 0.5f, y + 0.5f);
            if (!covered(wa, b, c) || !covered(wb, c, a) || !covered(wc, a, b))
                continue;
            wa *= inv;
            wb *= inv;
            wc *= inv;
            unsigned idx = y * target.pitch + x;
            unsigned z = (unsigned)(wa * a->z + wb * b->z + wc * c->z + 0.5f);
            if (!ztest || (ztest == 2 && z < target.depth[idx]) || (ztest == 3 && z <= target.depth[idx]))
                continue;
            uint32_t tex = textured ? sample(texture, wa * a->u + wb * b->u + wc * c->u,
                                             wa * a->v + wb * b->v + wc * c->v, state->clamp) : 0;
            unsigned alpha = interpolate(a->color, b->color, c->color, 24, wa, wb, wc);
            if (textured && texture_alpha)
                alpha = replace ? tex >> 24 : (alpha * (tex >> 24) + 127) / 255;
            if (!compare_alpha(atest, alpha, aref))
                continue;
            uint32_t dst = target.pixels[idx], result = alpha << 24;
            for (unsigned shift = 0; shift < 24; shift += 8) {
                unsigned channel = interpolate(a->color, b->color, c->color, shift, wa, wb, wc);
                if (textured) {
                    unsigned texel = (tex >> shift) & 255;
                    channel = replace ? texel : (texel * channel + 127) / 255;
                }
                if (state->prim & 64) {
                    unsigned background = (dst >> shift) & 255;
                    unsigned keep = (state->alpha & 255) == 0x48 ? 255 : 255 - alpha;
                    channel = (channel * alpha + background * keep + 127) / 255;
                }
                result |= (channel > 255 ? 255 : channel) << shift;
            }
            target.pixels[idx] = (result & ~mask) | (dst & mask);
            if (write_depth)
                target.depth[idx] = z;
        }
    }
}

static int fill_sprite(GsRasterTarget target, const GsDrawState *state, RasterBounds bounds,
                       const GsDrawVertex *vertices)
{
    const GsDrawVertex *a = &vertices[0], *b = &vertices[4];
    uint32_t color = b->color;
    unsigned alpha = color >> 24;
    if ((state->prim & 64) && (alpha != 255 || (state->alpha & 255) == 0x48))
        return 0;
    unsigned atest = (state->test & 1) ? (state->test >> 1) & 7 : 1;
    unsigned aref = (state->test >> 4) & 255;
    if (!compare_alpha(atest, alpha, aref < 128 ? 2 * aref : 255))
        return 1;
    int x0 = clip((int)ceilf(fminf(a->x, b->x) - 0.5f), bounds.left, bounds.right);
    int x1 = clip((int)ceilf(fmaxf(a->x, b->x) - 0.5f), bounds.left, bounds.right);
    int y0 = clip((int)ceilf(fminf(a->y, b->y) - 0.5f), bounds.top, bounds.bottom);
    int y1 = clip((int)ceilf(fmaxf(a->y, b->y) - 0.5f), bounds.top, bounds.bottom);
    uint16_t z = (unsigned)(b->z + 0.5f);
    if ((state->zbuf >> 32) & 1) {
        for (int y = y0; y < y1; y++) {
            uint32_t *row = target.pixels + y * target.pitch;
            for (int x = x0; x < x1; x++)
                row[x] = color;
        }
    } else {
        for (int y = y0; y < y1; y++) {
            uint32_t *row = target.pixels + y * target.pitch;
            uint16_t *depth = target.depth + y * target.pitch;
            for (int x = x0; x < x1; x++) {
                row[x] = color;
                depth[x] = z;
            }
        }
    }
    return 1;
}

void gs_raster(GsRasterTarget target, GsRasterTexture texture, const GsDrawState *state,
               const GsDrawVertex *vertices, unsigned count)
{
    RasterBounds bounds = scissor_bounds(target, state->scissor);
    unsigned ztest = (state->test >> 16) & 1 ? (state->test >> 17) & 3 : 1;
    /* The GS front end emits a sprite as two adjacent triangles with identical
     * color and depth. Replace opaque, untextured pairs with a clipped fill. */
    if ((state->prim & 0x17) == 6 && !(state->frame >> 32) && ztest == 1 && count % 6 == 0) {
        for (unsigned i = 0; i < count; i += 6) {
            if (fill_sprite(target, state, bounds, vertices + i))
                continue;
            triangle(target, texture, state, bounds, vertices + i, vertices + i + 1, vertices + i + 2);
            triangle(target, texture, state, bounds, vertices + i + 3, vertices + i + 4, vertices + i + 5);
        }
        return;
    }
    for (unsigned i = 0; i + 2 < count; i += 3)
        triangle(target, texture, state, bounds, vertices + i, vertices + i + 1, vertices + i + 2);
}
