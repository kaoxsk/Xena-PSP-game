/* This synthetic IOP module uses no program or data from a game. */
#include "hle.h"
#include "hle_iop_host.h"

int ps2rc_vu1_smoke(void);
#ifdef HLE_PSP
void ps2rc_gs_smoke(void);
#endif

enum {
    START = 0x1000,
    WORKER = 0x1004,
    THREAD_DATA = 0x1020,
    RESULT = 0x10c0,
    DELAY_US = 20,
};

static void worker(IopCpu *cpu)
{
    uint32_t arg = cpu->r[4];
    IOP_SW(cpu->mem, RESULT, arg);
    cpu->r[4] = DELAY_US;
    iop_rt_builtin("thbase", 33, NULL)(cpu);  /* DelayThread */
    IOP_SW(cpu->mem, RESULT, arg + 1);
}

static void start(IopCpu *cpu)
{
    uint32_t arg = IOP_LW(cpu->mem, START);
    IOP_SW(cpu->mem, THREAD_DATA + 8, WORKER);
    IOP_SW(cpu->mem, THREAD_DATA + 12, 1024);
    IOP_SW(cpu->mem, THREAD_DATA + 16, 12);
    cpu->r[4] = THREAD_DATA;
    iop_rt_builtin("thbase", 4, NULL)(cpu);  /* CreateThread */
    if ((int32_t)cpu->r[2] <= 0)
        return;
    cpu->r[4] = cpu->r[2];
    cpu->r[5] = arg;
    iop_rt_builtin("thbase", 6, NULL)(cpu);  /* StartThread */
}

static IopFn function_at(uint32_t address)
{
    if (address == START)
        return start;
    return address == WORKER ? worker : NULL;
}

static IopRt *load_and_wait(HleIopHost *host, const IopModule *module)
{
    IopRtConfig config = {0};
    hle_iop_host_configure(host, &config);
    IopRt *runtime = iop_rt_create(&config);
    if (!runtime || iop_rt_mem_size(runtime) != (2u << 20) || IOP_LW(iop_rt_mem(runtime), RESULT))
        hle_die(NULL, "IOP smoke: allocation did not provide empty IOP RAM");
    if (iop_rt_load(runtime, module, 0, NULL, 8) != 0 ||
        IOP_LW(iop_rt_mem(runtime), RESULT) != *module->image)
        hle_die(NULL, "IOP smoke: worker did not enter the delay");
    return runtime;
}

static void resume(IopRt *runtime, uint32_t token)
{
    iop_rt_advance_us(runtime, DELAY_US - 1);
    iop_rt_run(runtime);
    if (IOP_LW(iop_rt_mem(runtime), RESULT) != token)
        hle_die(NULL, "IOP smoke: worker resumed early");
    iop_rt_advance_us(runtime, 1);
    iop_rt_run(runtime);
    if (IOP_LW(iop_rt_mem(runtime), RESULT) != token + 1)
        hle_die(NULL, "IOP smoke: worker did not resume");
}

void hle_pack_boot_init(void)
{
    if (!ps2rc_vu1_smoke())
        hle_die(NULL, "VIF1/VU1 smoke: stream, arithmetic, delay slots or XGKICK failed");
    hle_milestone("VIF1/VU1 synthetic program passed");
#ifdef HLE_PSP
    ps2rc_gs_smoke();
#endif
    static HleIopHost hosts[2];
    static const uint32_t tokens[2] = {0x1268, 0x2468};
    IopModule modules[2];
    for (unsigned i = 0; i < 2; i++) {
        modules[i] = (IopModule){
            .name = "synthetic-iop",
            .base = START,
            .entry = START,
            .image_size = 256,
            .file_size = sizeof tokens[i],
            .image = &tokens[i],
            .fn_at = function_at,
        };
    }
    IopRtConfig config = {0};
    hle_iop_host_configure(&hosts[0], &config);
    void *spu_ram = config.alloc(config.alloc_user, 2u << 20);
    if (!spu_ram)
        hle_die(NULL, "IOP smoke: can't reserve 2 MiB for audio");
    for (int pass = 0; pass < 2; pass++) {
        IopRt *first = load_and_wait(&hosts[0], &modules[0]);
        IopRt *second = load_and_wait(&hosts[1], &modules[1]);
        resume(first, tokens[0]);
        resume(second, tokens[1]);
        iop_rt_destroy(first);
        iop_rt_destroy(second);
        hle_iop_host_reset(&hosts[0]);
        hle_iop_host_reset(&hosts[1]);
    }
    config.free(config.alloc_user, spu_ram);
    hle_milestone("IOP coroutine smoke passed");
}
