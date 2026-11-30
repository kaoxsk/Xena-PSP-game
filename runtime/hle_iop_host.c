#include <stdlib.h>
#include <string.h>
#ifdef HLE_PSP
#include <pspsysmem.h>
#endif
#include "hle_iop_host.h"

struct HleIopContext {
    struct HleIopContext *next;
    hle_hostctx native;
    void *stack;
    size_t size;
    int in_use;
};

static void *make_context(void *user, size_t stack_size, void (*entry)(void))
{
    HleIopHost *host = user;
    HleIopContext *slot = host->contexts;
    for (; slot; slot = slot->next) {
        if (!slot->in_use && slot->size >= stack_size)
            break;
    }
    if (!slot) {
        slot = calloc(1, sizeof *slot);
        if (!slot)
            return NULL;
#ifdef HLE_PSP
        slot->stack = hle_plat_stack_alloc(stack_size);
#else
        slot->stack = malloc(stack_size);
#endif
        if (!slot->stack) {
            free(slot);
            return NULL;
        }
        slot->size = stack_size;
        slot->next = host->contexts;
        host->contexts = slot;
    }
    hle_plat_ctx_make(&slot->native, slot->stack, slot->size, entry);
    slot->in_use = 1;
    return &slot->native;
}

static void swap_context(void *user, void *from, void *to)
{
    (void)user;
    hle_plat_ctx_swap(from, to);
}

static void *scheduler_context(void *user)
{
    HleIopHost *host = user;
    return &host->scheduler;
}

#ifdef HLE_PSP
static void *iop_alloc(void *user, size_t size)
{
    (void)user;
    const size_t padding = sizeof(SceUID) + 63;
    if (size > SIZE_MAX - padding)
        return NULL;
    SceUID id = sceKernelAllocPartitionMemory(2, "ps2_iop_host", PSP_SMEM_High, size + padding, NULL);
    if (id < 0)
        return NULL;
    void *head = sceKernelGetBlockHeadAddr(id);
    if (!head) {
        sceKernelFreePartitionMemory(id);
        return NULL;
    }
    uintptr_t aligned = ((uintptr_t)head + padding) & ~(uintptr_t)63;
    unsigned char *payload = (void *)aligned;
    memcpy(payload - sizeof id, &id, sizeof id);
    memset(payload, 0, size);
    return payload;
}

static void iop_free(void *user, void *memory)
{
    (void)user;
    if (memory) {
        SceUID id;
        memcpy(&id, (unsigned char *)memory - sizeof id, sizeof id);
        sceKernelFreePartitionMemory(id);
    }
}
#else
static void *iop_alloc(void *user, size_t size)
{
    (void)user;
    return calloc(1, size);
}

static void iop_free(void *user, void *memory)
{
    (void)user;
    free(memory);
}
#endif

void hle_iop_host_configure(HleIopHost *host, IopRtConfig *config)
{
    config->coro = (IopCoroOps){host, make_context, swap_context, scheduler_context};
    config->alloc = iop_alloc;
    config->free = iop_free;
    config->alloc_user = NULL;
}

void hle_iop_host_reset(HleIopHost *host)
{
    for (HleIopContext *slot = host->contexts; slot; slot = slot->next)
        slot->in_use = 0;
}
