#include "gif.h"

#include <string.h>

static unsigned next_register(GifPath *path)
{
    unsigned reg = (path->registers >> (4 * path->slot)) & 15;
    if (++path->slot == path->nreg)
        path->slot = 0;
    path->remaining--;
    return reg;
}

static void packed(GifPath *path, const GifSink *sink, uint64_t low, uint64_t high)
{
    unsigned reg = next_register(path);
    switch (reg) {
    case 0xe:
        reg = high & 255;
        break;
    case 1:
        low = (low & 255) | ((low >> 24) & 0xff00) |
              ((high << 16) & 0xff0000) | ((high >> 8) & 0xff000000) | (uint64_t)path->q << 32;
        break;
    case 2: path->q = (uint32_t)high; break;
    case 3: low = (low & 0x3fff) | ((low >> 16) & 0x3fff0000); break;
    case 4: case 5: case 12: case 13: {
        uint64_t xy = (low & 0xffff) | ((low >> 16) & 0xffff0000);
        uint32_t z = reg == 4 || reg == 12 ? ((high >> 4) & 0xffffff) | ((high >> 12) & 0xff000000) :
                     (uint32_t)high;
        low = xy | (uint64_t)z << 32;
        if ((high >> 47) & 1 && reg < 8)
            reg += 8;
        break;
    }
    case 0xb: case 0xf: return;
    }
    sink->reg(sink->user, reg, low);
}

static void decode(GifPath *path, const GifSink *sink, const unsigned char *data)
{
    uint64_t words[2];
    memcpy(words, data, sizeof words);
    if (!path->remaining) {
        uint64_t tag = words[0];
        path->registers = words[1];
        path->format = (tag >> 58) & 3;
        path->slot = 0;
        path->q = 0x3f800000;
        path->nreg = tag >> 60;
        if (!path->nreg)
            path->nreg = 16;
        path->remaining = (tag & 0x7fff) * (path->format < 2 ? path->nreg : 1);
        if (path->format == 0 && (tag >> 46) & 1)
            sink->reg(sink->user, 0, (tag >> 47) & 0x7ff);
    } else if (path->format == 0) {
        packed(path, sink, words[0], words[1]);
    } else if (path->format == 1) {
        sink->reg(sink->user, next_register(path), words[0]);
        if (path->remaining)
            sink->reg(sink->user, next_register(path), words[1]);
    } else {
        sink->image(sink->user, data, 16);
        path->remaining--;
    }
}

void gif_feed(GifPath *path, const GifSink *sink, const void *data, size_t size)
{
    const unsigned char *bytes = data;
    if (path->buffered) {
        size_t take = 16 - path->buffered;
        if (take > size)
            take = size;
        memcpy(path->tail + path->buffered, bytes, take);
        path->buffered += take;
        bytes += take;
        size -= take;
        if (path->buffered != 16)
            return;
        path->buffered = 0;
        decode(path, sink, path->tail);
    }
    while (size >= 16) {
        if (path->format >= 2 && path->remaining) {
            size_t blocks = size / 16;
            if (blocks > path->remaining)
                blocks = path->remaining;
            sink->image(sink->user, bytes, blocks * 16);
            path->remaining -= blocks;
            bytes += blocks * 16;
            size -= blocks * 16;
        } else {
            decode(path, sink, bytes);
            bytes += 16;
            size -= 16;
        }
    }
    if (size) {
        memcpy(path->tail, bytes, size);
        path->buffered = size;
    }
}
