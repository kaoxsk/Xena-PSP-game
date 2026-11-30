#ifndef PS2RC_GS_TEXTURE_H
#define PS2RC_GS_TEXTURE_H

#include <stddef.h>
#include <stdint.h>

#define GS_MEMORY_SIZE (4u << 20)

typedef struct {
    unsigned mode, base, pitch, x, y, width, height, pixel;
    unsigned row, column, buffered;
    unsigned char tail[4];
} GsUpload;

int gs_upload_begin(GsUpload *upload, uint64_t blit, uint64_t pos, uint64_t region, unsigned direction);
void gs_upload_feed(GsUpload *upload, unsigned char *memory, const void *data, size_t size);
/* Return a linear PSP texture, reduced to 512 texels on an oversized axis. */
int gs_texture_rgba(const unsigned char *memory, uint64_t tex0, uint64_t texa, uint32_t *out,
                    size_t capacity, unsigned *width, unsigned *height, unsigned *pitch);

#endif
