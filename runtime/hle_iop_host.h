#ifndef HLE_IOP_HOST_H
#define HLE_IOP_HOST_H

#include "hle_plat.h"
#include "iop_rt.h"

typedef struct HleIopContext HleIopContext;

/* Each IOP runtime gets its own scheduler context. The stack pool is reusable
 * after destroying that runtime. An embedding should keep it for the session. */
typedef struct {
    hle_hostctx scheduler;
    HleIopContext *contexts;
} HleIopHost;

void hle_iop_host_configure(HleIopHost *host, IopRtConfig *config);
void hle_iop_host_reset(HleIopHost *host);

#endif
