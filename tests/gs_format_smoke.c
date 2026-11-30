#include "gif.h"
#include "gs_texture.h"

#include <assert.h>
#include <string.h>

typedef struct {
    uint64_t values[4];
    unsigned regs[4], count;
    unsigned char image[16];
    size_t size;
} Record;

static void record_reg(void *user, unsigned reg, uint64_t value)
{
    Record *test = user;
    assert(test->count < 4);
    test->values[test->count] = value;
    test->regs[test->count++] = reg;
}

static void record_image(void *user, const void *data, size_t size)
{
    Record *test = user;
    assert(test->size + size <= sizeof(test->image));
    memcpy(test->image + test->size, data, size);
    test->size += size;
}

static void split_gif(void)
{
    const uint64_t packets[][2] = {
        {UINT64_C(0x1000000000008001), 14}, {0x11223344, 0x51},
        {UINT64_C(0x2400000000008001), 0x31}, {0x3344, 0xaabbccdd},
        {UINT64_C(0x0800000000008001), 0}, {0x88776655, 0x44332211},
    };
    Record test = {0};
    GifPath path = {0};
    GifSink sink = {record_reg, record_image, &test};
    const unsigned char *bytes = (const void *)packets;
    for (size_t i = 0; i < sizeof(packets); i += 3)
        gif_feed(&path, &sink, bytes + i, 3);
    assert(test.count == 3 && test.size == sizeof(test.image));
    assert(test.regs[0] == 0x51 && test.values[0] == 0x11223344);
    assert(test.regs[1] == 1 && test.values[1] == 0x3344);
    assert(test.regs[2] == 3 && test.values[2] == 0xaabbccdd);
    assert(!memcmp(test.image, packets[5], sizeof(test.image)));
}

static void split_upload(void)
{
    static unsigned char vram[GS_MEMORY_SIZE];
    uint32_t colors[] = {0x80112233, 0x40445566, 0xff8899aa, 0x00ddeeff};
    const unsigned char *bytes = (const void *)colors;
    unsigned width, height, pitch;
    uint32_t texture[8] = {0};
    GsUpload upload;
    const uint64_t blit = UINT64_C(1) << 48 | UINT64_C(0x200) << 32;
    const uint64_t region = UINT64_C(2) << 32 | 2;
    const uint64_t tex0 = UINT64_C(1) << 30 | UINT64_C(1) << 26 | 1 << 14 | 0x200;
    assert(gs_upload_begin(&upload, blit, 0, region, 0));
    gs_upload_feed(&upload, vram, bytes, 3);
    gs_upload_feed(&upload, vram, bytes + 3, 7);
    gs_upload_feed(&upload, vram, bytes + 10, 6);
    assert(!memcmp(vram + 0x20000, colors, sizeof(colors)));
    assert(gs_texture_rgba(vram, tex0, 0, texture, 8, &width, &height, &pitch));
    assert(width == 2 && height == 2 && pitch == 4);
    assert(texture[0] == 0xff112233 && texture[1] == 0x80445566);
    assert(texture[4] == 0xff8899aa && texture[5] == 0x00ddeeff);
}

static void indexed_upload(void)
{
    static unsigned char vram[GS_MEMORY_SIZE];
    const uint32_t palette[] = {0x80ff0000, 0x8000ff00, 0x800000ff, 0x80808080};
    const uint64_t palette_blit = UINT64_C(1) << 48 | UINT64_C(0x500) << 32;
    const uint64_t texture_blit = UINT64_C(0x14) << 56 | UINT64_C(2) << 48 | UINT64_C(0x600) << 32;
    const uint64_t tex0 = UINT64_C(0x500) << 37 | UINT64_C(2) << 26 | 0x14 << 20 | 2 << 14 | 0x600;
    const unsigned char indices[] = {0x21, 0x03};
    unsigned width, height, pitch;
    uint32_t texture[4] = {0};
    GsUpload upload;
    assert(gs_upload_begin(&upload, palette_blit, 0, UINT64_C(1) << 32 | 4, 0));
    gs_upload_feed(&upload, vram, palette, sizeof(palette));
    assert(gs_upload_begin(&upload, texture_blit, 0, UINT64_C(1) << 32 | 3, 0));
    gs_upload_feed(&upload, vram, indices, 1);
    gs_upload_feed(&upload, vram, indices + 1, 1);
    assert(gs_texture_rgba(vram, tex0, 0, texture, 4, &width, &height, &pitch));
    assert(width == 4 && height == 1 && pitch == 4);
    assert(texture[0] == 0xff00ff00 && texture[1] == 0xff0000ff);
    assert(texture[2] == 0xff808080 && texture[3] == 0xffff0000);
}

static void wide_texture(void)
{
    static unsigned char vram[GS_MEMORY_SIZE];
    uint16_t pixels[2048] = {[0] = 0x801f, [1] = 0xfc00, [2] = 0x83e0, [1022] = 0xfc00, [1024] = 0x83e0};
    uint32_t texture[1024];
    const uint64_t blit = UINT64_C(0xa) << 56 | UINT64_C(16) << 48;
    const uint64_t tex0 = UINT64_C(1) << 30 | UINT64_C(10) << 26 | UINT64_C(0xa) << 20 | UINT64_C(16) << 14;
    unsigned width, height, pitch;
    GsUpload upload;
    assert(gs_upload_begin(&upload, blit, 0, UINT64_C(2) << 32 | 1024, 0));
    gs_upload_feed(&upload, vram, pixels, sizeof(pixels));
    assert(gs_texture_rgba(vram, tex0, UINT64_C(0x80) << 32, texture, 1024, &width, &height, &pitch));
    assert(width == 512 && height == 2 && pitch == 512);
    assert(texture[0] == 0xff0000f8 && texture[1] == 0xff00f800);
    assert(texture[511] == 0xfff80000 && texture[512] == 0xff00f800);
}

int main(void)
{
    split_gif();
    split_upload();
    indexed_upload();
    wide_texture();
}
