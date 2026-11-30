#ifndef PS2RC_VIF1_H
#define PS2RC_VIF1_H

#include "vu1.h"

typedef struct Vif1 Vif1;
typedef int (*Vif1Gif)(void *user, unsigned path, const void *data, size_t size);

enum Vif1Status { VIF1_OK, VIF1_BAD_INPUT, VIF1_UNKNOWN_COMMAND, VIF1_MICROPROGRAM, VIF1_GIF_REJECTED };

/* The caller owns the VU1 state. Keep it alive until the VIF1 state is destroyed. */
Vif1 *vif1_create(Vu1 *vu);
void vif1_destroy(Vif1 *vif);
/* A diagnostic can suspend MSCAL/MSCNT while continuing to load VIF and DIRECT data. */
void vif1_set_program_execution(Vif1 *vif, int enabled);
/* Accepts successive little-endian word blocks, including both halves of split payloads.
 * The GIF callback receives path 1 (XGKICK) or path 2 (DIRECT). Return nonzero to accept data. */
enum Vif1Status vif1_feed(Vif1 *vif, const void *data, size_t size, Vif1Gif gif, void *user);
unsigned vif1_command(const Vif1 *vif);
enum Vu1Status vif1_vu_status(const Vif1 *vif);

#endif
