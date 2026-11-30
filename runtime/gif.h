#ifndef PS2RC_GIF_H
#define PS2RC_GIF_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint64_t registers;
    uint32_t remaining, q;
    unsigned format, nreg, slot, buffered;
    unsigned char tail[16];
} GifPath;

typedef struct {
    void (*reg)(void *user, unsigned reg, uint64_t value);
    void (*image)(void *user, const void *data, size_t size);
    void *user;
} GifSink;

void gif_feed(GifPath *path, const GifSink *sink, const void *data, size_t size);

#endif
