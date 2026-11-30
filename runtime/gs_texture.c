#include "gs_texture.h"

#include <string.h>

enum { PSM32 = 0x00, PSM16 = 0x02, PSM16S = 0x0a, PSM8 = 0x13, PSM4 = 0x14 };

static unsigned bit(unsigned value, unsigned position) { return (value >> position) & 1; }

static unsigned block(unsigned mode, unsigned x, unsigned y)
{
    if (mode == PSM32 || mode == PSM8)
        return bit(x, 0) | bit(y, 0) << 1 | bit(x, 1) << 2 | bit(y, 1) << 3 | bit(x, 2) << 4;
    if (mode == PSM16S)
        return bit(y, 0) | bit(x, 0) << 1 | bit(y, 2) << 2 | bit(y, 1) << 3 | bit(x, 1) << 4;
    return bit(y, 0) | bit(x, 0) << 1 | bit(y, 1) << 2 | bit(x, 1) << 3 | bit(y, 2) << 4;
}

static unsigned column(unsigned mode, unsigned x, unsigned y)
{
    switch (mode) {
    case PSM32:
        return bit(x, 0) | bit(y, 0) << 1 | (x & 6) << 1 | (y & 6) << 3;
    case PSM16: case PSM16S:
        return bit(x, 3) | bit(x, 0) << 1 | bit(y, 0) << 2 | (x & 6) << 2 | (y & 6) << 4;
    default: {
        unsigned toggle = bit(x, 2) ^ bit(y, 1) ^ bit(y, 2);
        if (mode == PSM8)
            return bit(y, 1) | bit(x, 3) << 1 | bit(x, 0) << 2 | bit(y, 0) << 3 |
                   bit(x, 1) << 4 | toggle << 5 | (y & 12) << 4;
        return bit(y, 1) | (x & 24) >> 2 | bit(x, 0) << 3 | bit(y, 0) << 4 |
               bit(x, 1) << 5 | toggle << 6 | (y & 12) << 5;
    }
    }
}

static inline unsigned nibble_address(unsigned mode, unsigned base, unsigned pitch, unsigned x, unsigned y,
                                      unsigned pw, unsigned ph, unsigned bw, unsigned bh, unsigned scale)
{
    unsigned page = x / pw + y / ph * (pitch / (pw / 64));
    unsigned origin = base + 32 * page + block(mode, x % pw / bw, y % ph / bh);
    return ((origin << 9) + scale * column(mode, x % bw, y % bh)) & (2 * GS_MEMORY_SIZE - 1);
}

/* A nibble address covers all formats. Larger pixels start on byte boundaries. */
static unsigned offset(unsigned mode, unsigned base, unsigned pitch, unsigned x, unsigned y)
{
    switch (mode) {
    case PSM32:  return nibble_address(PSM32,  base, pitch, x, y, 64, 32, 8, 8, 8);
    case PSM16:  return nibble_address(PSM16,  base, pitch, x, y, 64, 64, 16, 8, 4);
    case PSM16S: return nibble_address(PSM16S, base, pitch, x, y, 64, 64, 16, 8, 4);
    case PSM8:   return nibble_address(PSM8,   base, pitch, x, y, 128, 64, 16, 16, 2);
    default:     return nibble_address(PSM4,   base, pitch, x, y, 128, 128, 32, 16, 1);
    }
}

static int supported(unsigned mode)
{
    return mode == PSM32 || mode == PSM16 || mode == PSM16S || mode == PSM8 || mode == PSM4;
}

int gs_upload_begin(GsUpload *u, uint64_t blit, uint64_t pos, uint64_t region, unsigned direction)
{
    *u = (GsUpload){0};
    unsigned mode = (blit >> 56) & 63, pitch = (blit >> 48) & 63;
    unsigned width = region & 4095, height = (region >> 32) & 4095;
    if (direction || !supported(mode) || !pitch || !width || width > 1024 || !height || height > 1024)
        return 0;
    u->mode = mode;
    u->base = (blit >> 32) & 0x3fff;
    u->pitch = pitch;
    u->x = (pos >> 32) & 2047;
    u->y = (pos >> 48) & 2047;
    u->width = width;
    u->height = height;
    return 1;
}

void gs_upload_feed(GsUpload *u, unsigned char *memory, const void *data, size_t size)
{
    const unsigned char *bytes = data;
    unsigned total = u->width * u->height;
    if (u->pixel >= total)
        return;
    unsigned pixel_bytes = u->mode == PSM32 ? 4 : u->mode == PSM16 || u->mode == PSM16S ? 2 : 1;
    while (size && u->pixel < total) {
        unsigned addr = offset(u->mode, u->base, u->pitch, u->x + u->column, u->y + u->row);
        if (u->mode == PSM4) {
            unsigned shift = (addr & 1) * 4;
            unsigned nibble = (*bytes >> ((u->pixel & 1) * 4)) & 15;
            memory[addr >> 1] = (memory[addr >> 1] & ~(15u << shift)) | nibble << shift;
            if (u->pixel & 1) {
                bytes++;
                size--;
            }
        } else if (!u->buffered && size >= pixel_bytes) {
            memcpy(memory + (addr >> 1), bytes, pixel_bytes);
            bytes += pixel_bytes;
            size -= pixel_bytes;
        } else {
            while (size && u->buffered < pixel_bytes) {
                u->tail[u->buffered++] = *bytes++;
                size--;
            }
            if (u->buffered < pixel_bytes)
                return;
            memcpy(memory + (addr >> 1), u->tail, pixel_bytes);
            u->buffered = 0;
        }
        u->pixel++;
        if (++u->column == u->width) {
            u->column = 0;
            u->row++;
        }
    }
}

static uint32_t palette(const unsigned char *memory, unsigned base, unsigned mode, unsigned index)
{
    unsigned low = column(PSM32, index & 7, bit(index, 3));
    if (mode == PSM8)
        low |= (index & 16) << 2 | (index & 96) >> 1 | (index & 128);
    unsigned addr = ((base << 8) + low * 4) & (GS_MEMORY_SIZE - 1);
    uint32_t value;
    memcpy(&value, memory + addr, sizeof value);
    return value;
}

int gs_texture_rgba(const unsigned char *memory, uint64_t tex0, uint64_t texa, uint32_t *out,
                    size_t capacity, unsigned *width, unsigned *height, unsigned *pitch)
{
    unsigned mode = (tex0 >> 20) & 63, base = tex0 & 0x3fff, gs_pitch = (tex0 >> 14) & 63;
    unsigned source_width = 1u << ((tex0 >> 26) & 15);
    unsigned source_height = 1u << ((tex0 >> 30) & 15);
    if (!supported(mode) || source_width > 1024 || source_height > 1024)
        return 0;
    /* The PSP GE accepts at most 512 texels per axis. Keep the source pitch
     * for GS addressing and reduce only the axes that exceed that limit. */
    unsigned w = source_width > 512 ? 512 : source_width;
    unsigned h = source_height > 512 ? 512 : source_height;
    unsigned row = w < 4 ? 4 : w;
    if (row * h > capacity)
        return 0;
    if ((mode == PSM4 || mode == PSM8) && ((tex0 >> 51) & 31))
        return 0;
    unsigned clut = (tex0 >> 37) & 0x3fff;
    unsigned x_step = source_width / w, y_step = source_height / h;
    for (unsigned y = 0; y < h; y++) {
        for (unsigned x = 0; x < w; x++) {
            unsigned addr = offset(mode, base, gs_pitch, x * x_step, y * y_step);
            uint32_t color;
            if (mode == PSM32) {
                memcpy(&color, memory + (addr >> 1), sizeof color);
            } else if (mode == PSM8 || mode == PSM4) {
                unsigned index = memory[addr >> 1];
                if (mode == PSM4)
                    index = (index >> ((addr & 1) * 4)) & 15;
                color = palette(memory, clut, mode, index);
            } else {
                uint16_t rgb;
                memcpy(&rgb, memory + (addr >> 1), sizeof rgb);
                unsigned alpha = (rgb & 0x8000 ? texa >> 32 : texa) & 255;
                if ((texa & 0x8000) && !(rgb & 0x7fff))
                    alpha = 0;
                color = (rgb & 31) << 3 | (rgb & 0x3e0) << 6 | (rgb & 0x7c00) << 9 | alpha << 24;
            }
            unsigned alpha = color >> 24;
            out[y * row + x] = (color & 0x00ffffff) | (alpha >= 128 ? 255u : alpha * 2) << 24;
        }
    }
    *width = w;
    *height = h;
    *pitch = row;
    return 1;
}
