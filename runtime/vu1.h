#ifndef PS2RC_VU1_H
#define PS2RC_VU1_H

#include <stddef.h>
#include <stdint.h>

typedef struct Vu1 Vu1;
/* XGKICK supplies one little-endian GIF packet. Return nonzero to accept it. */
typedef int (*Vu1Gif)(void *user, const void *data, size_t size);

enum Vu1Status {
    VU1_OK, VU1_BAD_UPLOAD, VU1_UNKNOWN_INSTRUCTION,
    VU1_STEP_LIMIT, VU1_BAD_GIF_PACKET, VU1_GIF_REJECTED,
};

Vu1 *vu1_create(void);
void vu1_destroy(Vu1 *vu);
uint32_t *vu1_data(Vu1 *vu);
unsigned vu1_pc(const Vu1 *vu);
/* MPG supplies little-endian lower/upper word pairs. Uploads wrap at 2,048 pairs. */
enum Vu1Status vu1_upload(Vu1 *vu, unsigned address, const void *data, size_t size);
/* A negative start resumes at the saved microprogram counter (MSCNT). */
enum Vu1Status vu1_run(Vu1 *vu, int start, unsigned top, unsigned itop, Vu1Gif gif, void *user);

#endif
