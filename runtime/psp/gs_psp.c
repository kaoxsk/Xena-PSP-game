/* Experimental PSP GE back-end for the portable GIF and VIF1 decoders. */
#include "gif.h"
#include "gs_raster.h"
#include "gs_texture.h"
#include "hle.h"
#include "hle_cfg.h"
#include "vif1.h"

#include <pspdisplay.h>
#include <pspge.h>
#include <pspgu.h>
#include <pspkernel.h>

#include <math.h>
#include <stdlib.h>
#include <string.h>

enum { GS_PRIV, GS_VIF1, GS_FRAME, GS_GIF };
enum {
    WIDTH = 480, HEIGHT = 272, STRIDE = 512, GS_SIDE = 512,
    COLOR_BYTES = STRIDE * HEIGHT * 4, TEXTURE_PIXELS = 512 * 512, BATCH_SIZE = 384,
    LIST_VERTICES = 2048, LIST_BATCHES = 64,
    HALF_PITCH = STRIDE / 2, HALF_COLOR = 2 * COLOR_BYTES,
    HALF_DEPTH = HALF_COLOR + HALF_PITCH * HALF_PITCH * 4
};

typedef struct {
    float u, v, q, x, y, z;
    uint32_t color;
} GsVertex;

static struct {
    Vu1 *vu;
    Vif1 *vif;
    unsigned char *vram;
    uint32_t *texture;
    SceUID memory;
    GifPath gif[4];
    GsUpload upload;
    uint64_t regs[128];
    GsVertex queue[3], fan_first;
    unsigned queued;
    GsDrawState batch;
    GsDrawVertex vertices[BATCH_SIZE];
    unsigned count, list_vertices, list_batches;
    unsigned tw, th, pitch;
    uint64_t cached_tex0, cached_texa;
    unsigned frames, submitted, uploads, missing_textures, ignored_primitives;
    uint32_t render_from;
    int started, failed, gu_ready, frame_dirty, texture_valid, list_open;
    unsigned software_scale, raster_width, raster_height, raster_pitch;
    uintptr_t software_vram;
    enum Vif1Status last_vif_error;
} gs;

/* Keep vertex data outside the command list so the GE can consume multiple draws
 * from one list while the decoder fills the next part of the vertex buffer. */
static GsDrawVertex ge_vertices[LIST_VERTICES] __attribute__((aligned(64)));
static uint32_t display_list[16384] __attribute__((aligned(64)));

static int start_receiver(void)
{
    if (gs.started)
        return !gs.failed;
    gs.started = 1;
    const char *render_from = hle_cfg_get("gs_render_from");
    gs.render_from = render_from ? strtoul(render_from, NULL, 10) : 0;
    const char *software = hle_cfg_get("gs_software");
    if (software && strcmp(software, "2") == 0)
        gs.software_scale = 2;
    else if (software && strcmp(software, "1") == 0)
        gs.software_scale = 1;
    gs.raster_width = WIDTH;
    gs.raster_height = HEIGHT;
    gs.raster_pitch = STRIDE;
    if (gs.software_scale == 2) {
        gs.raster_width /= 2;
        gs.raster_height /= 2;
        gs.raster_pitch = HALF_PITCH;
    }
    if (gs.software_scale)
        gs.software_vram = (uintptr_t)sceGeEdramGetAddr();
    gs.memory = sceKernelAllocPartitionMemory(2, "GS textures", PSP_SMEM_High,
                                              GS_MEMORY_SIZE + TEXTURE_PIXELS * 4 + 64, NULL);
    if (gs.memory >= 0) {
        uintptr_t beginning = (uintptr_t)sceKernelGetBlockHeadAddr(gs.memory);
        gs.vram = (void *)((beginning + 63) & ~(uintptr_t)63);
        gs.texture = (void *)(gs.vram + GS_MEMORY_SIZE);
        memset(gs.vram, 0, GS_MEMORY_SIZE);
    }
    gs.vu = vu1_create();
    gs.vif = gs.vu ? vif1_create(gs.vu) : NULL;
    gs.failed = !gs.vif || !gs.vram;
    if (gs.failed)
        LOG("GS PSP: insufficient memory for VIF1/VRAM\n");
    return !gs.failed;
}

static void start_gu(void)
{
    sceGuInit();
    sceGuStart(GU_DIRECT, display_list);
    sceGuDrawBuffer(GU_PSM_8888, (void *)0, STRIDE);
    sceGuDispBuffer(WIDTH, HEIGHT, (void *)COLOR_BYTES, STRIDE);
    if (gs.software_scale == 2)
        sceGuDepthBuffer((void *)HALF_DEPTH, HALF_PITCH);
    else
        sceGuDepthBuffer((void *)(2 * COLOR_BYTES), STRIDE);
    sceGuOffset(2048 - WIDTH / 2, 2048 - HEIGHT / 2);
    sceGuViewport(2048, 2048, WIDTH, HEIGHT);
    sceGuDepthRange(0, 65535);
    sceGuScissor(0, 0, WIDTH, HEIGHT);
    sceGuEnable(GU_SCISSOR_TEST);
    sceGuDisable(GU_CULL_FACE);
    sceGuShadeModel(GU_SMOOTH);
    sceGuFinish();
    sceGuSync(GU_SYNC_LIST, GU_SYNC_WAIT);
    gs.gu_ready = 1;
}

static unsigned scaled_alpha(unsigned alpha)
{
    return alpha < 128 ? 2 * alpha : 255;
}

static void finish_list(void)
{
    if (!gs.list_open)
        return;
    /* Queue the complete list at once. Incremental GU_DIRECT submission lost
     * the tail draw in PPSSPP's interpreter during the framebuffer smoke test. */
    sceGuFinish();
    int status = sceGuSendList(GU_TAIL, display_list, NULL);
    if (status < 0)
        LOG("GS PSP: cannot submit the GE list (%08x)\n", status);
    else
        sceGuSync(GU_SYNC_SEND, GU_SYNC_WAIT);
    gs.list_open = 0;
}

static void open_list(void)
{
    sceGuStart(GU_SEND, display_list);
    sceGuEnable(GU_SCISSOR_TEST);
    sceGuDrawBufferList(GU_PSM_8888, (void *)((gs.frames & 1) ? COLOR_BYTES : 0), STRIDE);
    gs.list_open = 1;
    gs.list_vertices = gs.list_batches = 0;
}

static void *software_buffer(unsigned offset)
{
    return (void *)((gs.software_vram + offset) | 0x40000000u);
}

static void draw_software(void)
{
    if (gs.software_scale == 1 && !gs.frames && !gs.frame_dirty)
        sceDisplaySetMode(0, WIDTH, HEIGHT);
    unsigned color = (gs.frames & 1) * COLOR_BYTES, depth = 2 * COLOR_BYTES;
    if (gs.software_scale == 2) {
        color = HALF_COLOR;
        depth = HALF_DEPTH;
    }
    GsRasterTarget target = {software_buffer(color), software_buffer(depth),
                             gs.raster_width, gs.raster_height, gs.raster_pitch, GS_SIDE};
    if (!gs.frame_dirty) {
        size_t count = gs.raster_pitch * gs.raster_height;
        memset(target.pixels, 0, count * sizeof(*target.pixels));
        memset(target.depth, 0, count * sizeof(*target.depth));
        gs.frame_dirty = 1;
    }
    GsRasterTexture texture = {gs.texture, gs.tw, gs.th, gs.pitch};
    gs_raster(target, texture, &gs.batch, gs.vertices, gs.count);
}

static void draw_batch(void)
{
    if (!gs.count)
        return;
    if (gs.software_scale) {
        draw_software();
        gs.submitted += gs.count / 3;
        gs.count = 0;
        return;
    }
    GsDrawState *state = &gs.batch;
    if (!gs.gu_ready)
        start_gu();
    if (gs.list_vertices + gs.count > LIST_VERTICES || gs.list_batches == LIST_BATCHES)
        finish_list();
    if (!gs.list_open)
        open_list();
    if (!gs.frame_dirty) {
        sceGuScissor(0, 0, WIDTH, HEIGHT);
        sceGuDepthMask(GU_FALSE);
        sceGuPixelMask(0);
        sceGuClearColor(0xff000000);
        sceGuClearDepth(0);
        sceGuClear(GU_COLOR_BUFFER_BIT | GU_DEPTH_BUFFER_BIT);
        gs.frame_dirty = 1;
    }

    unsigned min_x = state->scissor & 2047, max_x = ((state->scissor >> 16) & 2047) + 1;
    unsigned min_y = (state->scissor >> 32) & 2047, max_y = ((state->scissor >> 48) & 2047) + 1;
    max_x = max_x < GS_SIDE ? max_x : GS_SIDE;
    max_y = max_y < GS_SIDE ? max_y : GS_SIDE;
    sceGuScissor(min_x * WIDTH / GS_SIDE, min_y * HEIGHT / GS_SIDE,
                 (max_x * WIDTH + GS_SIDE - 1) / GS_SIDE, (max_y * HEIGHT + GS_SIDE - 1) / GS_SIDE);

    if (state->prim & 0x10) {
        sceGuEnable(GU_TEXTURE_2D);
        sceGuTexMode(GU_PSM_8888, 0, 0, GU_FALSE);
        sceGuTexImage(0, gs.tw, gs.th, gs.pitch, gs.texture);
        sceGuTexFlush();
        sceGuTexFunc(((state->tex0 >> 35) & 3) == 1 ? GU_TFX_REPLACE : GU_TFX_MODULATE,
                     (state->tex0 >> 34) & 1 ? GU_TCC_RGBA : GU_TCC_RGB);
        int filter = (state->tex1 >> 5) & 1 ? GU_LINEAR : GU_NEAREST;
        sceGuTexFilter(filter, filter);
        sceGuTexWrap(state->clamp & 3 ? GU_CLAMP : GU_REPEAT,
                     (state->clamp >> 2) & 3 ? GU_CLAMP : GU_REPEAT);
    } else {
        sceGuDisable(GU_TEXTURE_2D);
    }
    if (state->prim & 0x40) {
        sceGuEnable(GU_BLEND);
        unsigned mode = state->alpha & 0xff;
        if (mode == 0x48)
            sceGuBlendFunc(GU_ADD, GU_SRC_ALPHA, GU_FIX, 0, 0xffffff);
        else
            sceGuBlendFunc(GU_ADD, GU_SRC_ALPHA, GU_ONE_MINUS_SRC_ALPHA, 0, 0);
    } else {
        sceGuDisable(GU_BLEND);
    }
    if (state->test & 1) {
        const int functions[] = {GU_NEVER, GU_ALWAYS, GU_LESS, GU_LEQUAL,
                                 GU_EQUAL, GU_GEQUAL, GU_GREATER, GU_NOTEQUAL};
        sceGuEnable(GU_ALPHA_TEST);
        sceGuAlphaFunc(functions[(state->test >> 1) & 7], scaled_alpha((state->test >> 4) & 255), 255);
    } else {
        sceGuDisable(GU_ALPHA_TEST);
    }
    if ((state->test >> 16) & 1) {
        const int functions[] = {GU_NEVER, GU_ALWAYS, GU_GEQUAL, GU_GREATER};
        sceGuEnable(GU_DEPTH_TEST);
        sceGuDepthFunc(functions[(state->test >> 17) & 3]);
    } else {
        sceGuDisable(GU_DEPTH_TEST);
    }
    sceGuDepthMask((state->zbuf >> 32) & 1);
    sceGuPixelMask((uint32_t)(state->frame >> 32));

    size_t bytes = gs.count * sizeof(GsDrawVertex);
    GsDrawVertex *vertices = ge_vertices + gs.list_vertices;
    memcpy(vertices, gs.vertices, bytes);
    sceKernelDcacheWritebackRange(vertices, bytes);
    sceGuDrawArray(GU_TRIANGLES, GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_2D,
                   gs.count, NULL, vertices);
    gs.list_vertices += gs.count;
    gs.list_batches++;
    gs.submitted += gs.count / 3;
    gs.count = 0;
}

static int same_state(const GsDrawState *a, const GsDrawState *b)
{
    return a->prim == b->prim && a->tex0 == b->tex0 && a->tex1 == b->tex1 && a->texa == b->texa &&
           a->clamp == b->clamp && a->test == b->test && a->scissor == b->scissor &&
           a->frame == b->frame && a->zbuf == b->zbuf && a->alpha == b->alpha;
}

static uint32_t vertex_color(uint32_t rgba, int modulate)
{
    uint32_t result = scaled_alpha(rgba >> 24) << 24;
    for (unsigned shift = 0; shift < 24; shift += 8) {
        unsigned channel = (rgba >> shift) & 255;
        result |= (modulate ? scaled_alpha(channel) : channel) << shift;
    }
    return result;
}

static void queue_primitive(const GsVertex *v, unsigned count, unsigned prim, unsigned ctx)
{
    if (hle_frame < gs.render_from)
        return;
    int textured = (prim & 0x10) != 0;
    GsDrawState state = {
        .tex0 = gs.regs[6 + ctx], .texa = gs.regs[0x3b], .tex1 = gs.regs[0x14 + ctx],
        .clamp = gs.regs[8 + ctx], .test = gs.regs[0x47 + ctx], .scissor = gs.regs[0x40 + ctx],
        .frame = gs.regs[0x4c + ctx], .zbuf = gs.regs[0x4e + ctx], .alpha = gs.regs[0x42 + ctx],
        .prim = prim & 0x57,
    };
    unsigned max_x = (state.scissor >> 16) & 2047, max_y = (state.scissor >> 48) & 2047;
    if ((state.scissor & 2047) > max_x || ((state.scissor >> 32) & 2047) > max_y ||
        (state.scissor & 2047) >= GS_SIDE || ((state.scissor >> 32) & 2047) >= GS_SIDE)
        return;
    if (gs.count && (gs.count + count > BATCH_SIZE || !same_state(&state, &gs.batch)))
        draw_batch();
    /* TCC and TFX change the GE combiner without changing any of the cached texels. */
    uint64_t texture_key = state.tex0 & ~(UINT64_C(7) << 34);
    if (textured && (!gs.texture_valid || gs.cached_tex0 != texture_key || gs.cached_texa != state.texa)) {
        draw_batch();
        finish_list();
        gs.texture_valid = gs_texture_rgba(gs.vram, state.tex0, state.texa, gs.texture,
                                           TEXTURE_PIXELS, &gs.tw, &gs.th, &gs.pitch);
        if (!gs.texture_valid) {
            gs.missing_textures++;
            return;
        }
        if (!gs.software_scale)
            sceKernelDcacheWritebackRange(gs.texture, gs.pitch * gs.th * sizeof(*gs.texture));
        gs.cached_tex0 = texture_key;
        gs.cached_texa = state.texa;
    }
    gs.batch = state;
    int modulate = textured && ((state.tex0 >> 35) & 3) != 1;
    int fixed_uv = (prim & 0x100) != 0;
    float u_scale = gs.tw, v_scale = gs.th;
    if (fixed_uv) {
        u_scale /= 1u << ((state.tex0 >> 26) & 15);
        v_scale /= 1u << ((state.tex0 >> 30) & 15);
    }
    for (unsigned i = 0; i < count; i++) {
        GsDrawVertex *out = &gs.vertices[gs.count++];
        float reciprocal = !fixed_uv && isfinite(v[i].q) && v[i].q != 0 ? 1.f / v[i].q : 1.f;
        out->u = v[i].u * reciprocal * u_scale;
        out->v = v[i].v * reciprocal * v_scale;
        out->color = vertex_color(v[i].color, modulate);
        out->x = v[i].x * (gs.raster_width / (float)GS_SIDE);
        out->y = v[i].y * (gs.raster_height / (float)GS_SIDE);
        out->z = v[i].z;
    }
}

static float as_float(uint32_t value)
{
    float result;
    memcpy(&result, &value, sizeof result);
    return result;
}

static void vertex(unsigned reg, uint64_t word)
{
    unsigned primitive = gs.regs[0] & 7;
    if (primitive < 3 || primitive > 6) {
        gs.ignored_primitives++;
        return;
    }
    unsigned prim = gs.regs[0x1a] & 1 ? gs.regs[0] : (gs.regs[0x1b] & ~7) | primitive;
    unsigned ctx = (prim >> 9) & 1;
    uint64_t offset = gs.regs[0x18 + ctx], rgba = gs.regs[1];
    unsigned zbits = (gs.regs[0x4e + ctx] >> 24) & 15;
    uint32_t depth = word >> 32;
    if (reg == 4 || reg == 12)
        depth &= 0xffffff;
    GsVertex v = {
        .x = ((int)(word & 65535) - (int)(offset & 65535)) * 0.0625f,
        .y = ((int)((word >> 16) & 65535) - (int)((offset >> 32) & 65535)) * 0.0625f,
        .z = zbits == 1 ? (depth & 0xffffff) >> 8 : zbits == 0 ? depth >> 16 : depth & 65535,
        .color = (uint32_t)rgba,
    };
    if (prim & 0x100) {
        uint64_t uv = gs.regs[3];
        v.u = (uv & 0x3fff) * 0.0625f;
        v.v = ((uv >> 16) & 0x3fff) * 0.0625f;
    } else {
        v.u = as_float((uint32_t)gs.regs[2]);
        v.v = as_float(gs.regs[2] >> 32);
        v.q = as_float(rgba >> 32);
    }

    if (!gs.queued)
        gs.fan_first = v;
    gs.queue[gs.queued++] = v;
    unsigned needed = primitive == 6 ? 2 : 3;
    if (gs.queued < needed)
        return;

    if (reg < 8) {
        GsVertex a = primitive == 5 ? gs.fan_first : gs.queue[0], b = gs.queue[1];
        if (primitive == 6) {
            a.color = b.color;
            a.z = b.z;
            GsVertex top_right = a, bottom_left = b;
            top_right.x = b.x;
            top_right.u = b.u;
            bottom_left.x = a.x;
            bottom_left.u = a.u;
            GsVertex sprite[] = {a, top_right, bottom_left, top_right, b, bottom_left};
            queue_primitive(sprite, 6, prim, ctx);
        } else {
            if (!(prim & 8))
                a.color = b.color = v.color;
            GsVertex triangle[] = {a, b, v};
            queue_primitive(triangle, 3, prim, ctx);
        }
    }
    if (primitive == 4 || primitive == 5) {
        gs.queue[0] = gs.queue[1];
        gs.queue[1] = gs.queue[2];
        gs.queued = 2;
    } else {
        gs.queued = 0;
    }
}

static void register_write(void *user, unsigned reg, uint64_t value)
{
    (void)user;
    if (reg >= sizeof(gs.regs) / sizeof(gs.regs[0]))
        return;
    gs.regs[reg] = value;
    switch (reg) {
    case 0: gs.queued = 0; break;
    case 4: case 5: case 12: case 13: vertex(reg, value); break;
    case 0x53:
        if (gs_upload_begin(&gs.upload, gs.regs[0x50], gs.regs[0x51], gs.regs[0x52], value & 3)) {
            draw_batch();
            gs.texture_valid = 0;
            gs.uploads++;
        }
        break;
    }
}

static void image_write(void *user, const void *data, size_t size)
{
    (void)user;
    gs_upload_feed(&gs.upload, gs.vram, data, size);
}

static int gif_write(void *user, unsigned path, const void *data, size_t size)
{
    (void)user;
    const GifSink sink = {register_write, image_write, NULL};
    gif_feed(&gs.gif[path], &sink, data, size);
    return 1;
}

/* Scale the software surface with a single opaque GE sprite. */
static void blit_half_surface(void)
{
    static const GsDrawVertex sprite[] = {
        {.color = UINT32_MAX},
        {.u = WIDTH / 2, .v = HEIGHT / 2, .color = UINT32_MAX, .x = WIDTH, .y = HEIGHT},
    };
    if (!gs.gu_ready)
        start_gu();
    open_list();
    sceGuScissor(0, 0, WIDTH, HEIGHT);
    sceGuEnable(GU_TEXTURE_2D);
    sceGuTexMode(GU_PSM_8888, 0, 0, GU_FALSE);
    sceGuTexImage(0, HALF_PITCH, HALF_PITCH, HALF_PITCH, (void *)(gs.software_vram + HALF_COLOR));
    sceGuTexFlush();
    sceGuTexFunc(GU_TFX_REPLACE, GU_TCC_RGB);
    sceGuTexWrap(GU_CLAMP, GU_CLAMP);
    sceGuTexFilter(GU_NEAREST, GU_NEAREST);
    sceGuDisable(GU_DEPTH_TEST);
    sceGuDisable(GU_ALPHA_TEST);
    sceGuDisable(GU_BLEND);
    sceGuDepthMask(GU_TRUE);
    sceGuPixelMask(0);
    memcpy(ge_vertices, sprite, sizeof sprite);
    sceKernelDcacheWritebackRange(ge_vertices, sizeof sprite);
    sceGuDrawArray(GU_SPRITES, GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_2D,
                   2, NULL, ge_vertices);
    finish_list();
}

static void present(void)
{
    draw_batch();
    finish_list();
    if (!gs.frame_dirty)
        return;
    if (gs.software_scale == 1) {
        sceDisplaySetFrameBuf((void *)(gs.software_vram + (gs.frames & 1) * COLOR_BYTES),
                              STRIDE, PSP_DISPLAY_PIXEL_FORMAT_8888, PSP_DISPLAY_SETBUF_NEXTFRAME);
    } else {
        if (gs.software_scale == 2)
            blit_half_surface();
        sceGuSwapBuffers();
        if (!gs.frames)
            sceGuDisplay(GU_TRUE);
    }
    if (!gs.frames)
        hle_milestone(gs.software_scale ? "PSP software first graphics frame" : "PSP GE first graphics frame");
    gs.frames++;
    gs.frame_dirty = 0;
}

void hle_pack_gs_data(unsigned stream, const void *data, uint32_t size)
{
    static int headless = -1;
    if (headless < 0) {
        const char *option = hle_cfg_get("gs_headless");
        headless = option && strcmp(option, "1") == 0;
    }
    if (headless)
        return;
    if (stream == GS_PRIV || (stream == GS_FRAME && !gs.started) || !start_receiver())
        return;
    if (stream == GS_VIF1) {
        vif1_set_program_execution(gs.vif, hle_frame >= gs.render_from);
        enum Vif1Status status = vif1_feed(gs.vif, data, size, gif_write, NULL);
        if (status != VIF1_OK && gs.last_vif_error != status) {
            LOG("GS PSP: VIF1 status=%d command=%02x VU1 status=%d\n",
                    status, vif1_command(gs.vif), vif1_vu_status(gs.vif));
            gs.last_vif_error = status;
        }
    } else if (stream == GS_GIF) {
        gif_write(NULL, 3, data, size);
    } else if (stream == GS_FRAME) {
        present();
    }
}

int hle_ge_shutdown(void)
{
    if (!gs.started)
        return 8;
    present();
    LOG("GS PSP: frames=%u triangles=%u uploads=%u missing_textures=%u ignored_primitives=%u\n",
            gs.frames, gs.submitted, gs.uploads, gs.missing_textures, gs.ignored_primitives);
    if (gs.gu_ready)
        sceGuTerm();
    vif1_destroy(gs.vif);
    vu1_destroy(gs.vu);
    if (gs.memory >= 0)
        sceKernelFreePartitionMemory(gs.memory);
    return 0;
}
