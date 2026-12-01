/* A synthetic texture and sprite sent through the MMIO GIF FIFO. */
#include "hle.h"

void hle_mem_write(R5900Ctx *cpu, uint32_t address, int size, uint64_t value);
void hle_mem_write128(R5900Ctx *cpu, uint32_t address, const R5900Reg128 *value);
void hle_gs_frame_end(void);
int hle_pack_gs_enabled(void);

static void gif(uint64_t low, uint64_t high)
{
    R5900Reg128 quadword = {.d = {low, high}};
    hle_mem_write128(NULL, 0x10006000, &quadword);
}

static void registers(unsigned count)
{
    gif(UINT64_C(0x1000000000008000) | count, 14);
}

static uint64_t xy(unsigned x, unsigned y)
{
    return (uint64_t)(16 * y) << 16 | (16 * x);
}

void ps2rc_gs_smoke(void)
{
    if (!hle_pack_gs_enabled()) {
        /* A disabled graphics receiver must not inspect this VIF1 payload. */
        hle_mem_write(NULL, 0x10009010, 4, 0x02000000);
        hle_mem_write(NULL, 0x10009020, 4, 1);
        hle_mem_write(NULL, 0x10009000, 4, 0x101);
        return;
    }

    /* Fill the first buffer with green. The pixel checks read the second frame. */
    registers(6);
    gif(1, 0x1a);
    gif(UINT64_C(511) << 48 | UINT64_C(511) << 16, 0x40);
    gif(0x8000ff00, 1);
    gif(6, 0);
    gif(xy(0, 0), 5);
    gif(xy(512, 512), 5);
    hle_gs_frame_end();

    registers(4);
    gif(UINT64_C(1) << 48, 0x50); /* PSMCT32, destination width 64 */
    gif(0, 0x51);
    gif(UINT64_C(4) << 32 | 4, 0x52);
    gif(0, 0x53);
    gif(UINT64_C(0x0800000000008004), 0); /* Four IMAGE quadwords. */
    for (unsigned row = 0; row < 4; row++)
        gif(UINT64_C(0x800000ff800000ff), UINT64_C(0x80ff000080ff0000));

    registers(10);
    gif(1, 0x1a); /* PRMODECONT */
    gif(UINT64_C(511) << 48 | UINT64_C(511) << 16, 0x40);
    gif(UINT64_C(1) << 35 | UINT64_C(1) << 34 | UINT64_C(2) << 30 | UINT64_C(2) << 26 | 1 << 14, 6);
    gif(5, 8); /* Clamp U and V. */
    gif(0x80000000, 1);
    gif(0x116, 0); /* Textured sprite with fixed UV. */
    gif(xy(0, 0), 3);
    gif(xy(64, 64), 5);
    gif(xy(4, 4), 3);
    gif(xy(448, 448), 5);

    /* Smooth STQ-mapped strip using a 16-bit depth buffer and GS alpha test. */
    registers(14);
    gif(0x5140b, 0x47);
    gif(0x0a000100, 0x4e);
    gif(0x44, 0x42);
    gif(UINT64_C(1) << 34 | UINT64_C(2) << 30 | UINT64_C(2) << 26 | 1 << 14, 6);
    gif(UINT64_C(0x3f80000080808080), 1);
    gif(0x5c, 0);
    gif(0, 2);
    gif(xy(4, 4) | UINT64_C(6) << 32, 5);
    gif(0x3f800000, 2);
    gif(xy(60, 4) | UINT64_C(6) << 32, 5);
    gif(UINT64_C(0x3f80000000000000), 2);
    gif(xy(4, 60) | UINT64_C(6) << 32, 5);
    gif(UINT64_C(0x3f8000003f800000), 2);
    gif(xy(60, 60) | UINT64_C(6) << 32, 5);

    /* Opaque sprite clipped on the right by the GS scissor. */
    registers(6);
    gif(0, 0x47);
    gif(UINT64_C(511) << 48 | UINT64_C(222) << 16, 0x40);
    gif(0x8000ff00, 1);
    gif(6, 0);
    gif(xy(200, 16), 5);
    gif(xy(240, 48), 5);
}
