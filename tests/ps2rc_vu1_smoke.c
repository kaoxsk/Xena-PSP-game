/* Synthetic program exercising arithmetic, delay slots and a wrapping XGKICK. */
#include "vif1.h"

#include <string.h>

#define LOWER_NOP 0x8000033cu
#define UPPER_NOP 0x2ffu

static int check_gif(void *user, const void *data, size_t size)
{
    static const uint32_t expected[] = {0x8001, 2u << 26, 0, 0, 1, 2, 3, 4};
    if (size != sizeof expected || memcmp(data, expected, size) != 0)
        return 0;
    ++*(unsigned *)user;
    return 1;
}

static int check_xgkick(void *user, unsigned path, const void *data, size_t size)
{
    return path == 1 && check_gif(user, data, size);
}

static int check_direct(void *user, unsigned path, const void *data, size_t size)
{
    const unsigned char *bytes = data;
    unsigned *pos = user;
    if (path != 2 || size > 16 - *pos)
        return 0;
    for (size_t i = 0; i < size; i++, ++*pos)
        if (bytes[i] != *pos)
            return 0;
    return 1;
}

static int check_float_edges(void)
{
    static const uint32_t program[][2] = {
        {(15u << 21) | (1u << 16), UPPER_NOP},                 /* LQ vf1,0(vi0) */
        {(15u << 21) | (2u << 16) | 1, UPPER_NOP},             /* LQ vf2,1(vi0) */
        {(8u << 25) | (15u << 21) | (1u << 16) | 0x7ff,
         (15u << 21) | (2u << 16) | (1u << 11) | (3u << 6) | 44},  /* vi1=0x7fff / SUB vf3,vf1,vf2 */
        {(0x1au << 25) | (2u << 16) | (1u << 11), UPPER_NOP}, /* FMAND vi2,vi1 */
        {(1u << 25) | (15u << 21) | (3u << 11) | 2, (1u << 30) | UPPER_NOP},
        {(5u << 25) | (8u << 21) | (2u << 16) | 3, UPPER_NOP} /* ISW.x vi2,3(vi0) */
    };
    static const uint32_t input[] = {
        0x3f800000, 0x7f7fffff, 0x00800001, 0xc0000000,
        0x3f800000, 0xff7fffff, 0x00800000, 0xbf800000,
    };
    /* The host harness can flush subnormal float conversions. The wide
     * reference arithmetic sets the underflow flag in either mode. */
    volatile double subnormal = 0x1p-149;
    float narrowed = (float)subnormal;
    uint32_t expected[] = {0, 0x7f7fffff, 0, 0xbf800000};
    memcpy(&expected[2], &narrowed, sizeof narrowed);
    Vu1 *vu = vu1_create();
    if (!vu)
        return 0;
    uint32_t *data = vu1_data(vu);
    memcpy(data, input, sizeof input);
    int passed = vu1_upload(vu, 0, program, sizeof program) == VU1_OK &&
                 vu1_run(vu, 0, 0, 0, NULL, NULL) == VU1_OK &&
                 memcmp(data + 8, expected, sizeof expected) == 0 && data[12] == 0x421a;
    vu1_destroy(vu);
    return passed;
}

int ps2rc_vu1_smoke(void)
{
    static const uint32_t program[][2] = {
        {(15u << 21) | (1u << 16) | 7, UPPER_NOP},                 /* LQ vf1,7(vi0) */
        {(8u << 25) | (1u << 16) | 1023,
         (15u << 21) | (1u << 16) | (1u << 11) | (2u << 6) | 40}, /* vi1=1023 / ADD vf2,vf1,vf1 */
        {(1u << 25) | (15u << 21) | (2u << 11) | 8, UPPER_NOP},   /* SQ vf2,8(vi0) */
        {(0x20u << 25) | 1, UPPER_NOP},                           /* branch to pair 5 */
        {(5u << 25) | (8u << 21) | (1u << 16) | 9, UPPER_NOP},    /* ISW.x in branch delay slot */
        {0x80000efc, (1u << 30) | UPPER_NOP},                      /* XGKICK vi1 / E */
        {(5u << 25) | (4u << 21) | (1u << 16) | 9, UPPER_NOP},    /* ISW.y after E */
    };
    static const uint32_t input[] = {0x3f800000, 0x40000000, 0x40400000, 0x40800000};
    static const uint32_t doubled[] = {0x40000000, 0x40800000, 0x40c00000, 0x41000000};
    Vu1 *vu = vu1_create();
    Vif1 *vif = vif1_create(vu);
    if (!vif) {
        vu1_destroy(vu);
        return 0;
    }
    uint32_t *data = vu1_data(vu);
    memcpy(data + 4 * 7, input, sizeof input);
    data[4 * 1023] = 0x8001;
    data[4 * 1023 + 1] = 2u << 26;
    for (unsigned i = 0; i < 4; i++)
        data[i] = i + 1;
    const uint32_t upload = 0x4a070000, call = 0x14000000;
    const uint32_t direct = 0x50000001;
    const unsigned char bytes[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
    const uint32_t unpack[] = {0x01000301, 0x30000000, 3, 4, 5, 6, 0x6c020010, 9, 10, 11, 12};
    unsigned packets = 0, pos = 0;
    vif1_set_program_execution(vif, 0);
    int passed = vif1_feed(vif, &direct, sizeof direct, check_direct, &pos) == VIF1_OK &&
        vif1_feed(vif, bytes, 4, check_direct, &pos) == VIF1_OK &&
        vif1_feed(vif, bytes + 4, 12, check_direct, &pos) == VIF1_OK && pos == 16 &&
        vif1_feed(vif, unpack, sizeof unpack, NULL, NULL) == VIF1_OK &&
        data[4 * 16] == 9 && data[4 * 17] == 3 && data[4 * 17 + 3] == 6 &&
        vif1_feed(vif, &upload, sizeof upload, NULL, NULL) == VIF1_OK &&
        vif1_feed(vif, program, 16, NULL, NULL) == VIF1_OK &&
        vif1_feed(vif, program + 2, sizeof program - 16, NULL, NULL) == VIF1_OK &&
        vif1_feed(vif, &call, sizeof call, check_xgkick, &packets) == VIF1_OK && packets == 0;
    vif1_set_program_execution(vif, 1);
    passed = passed &&
        vif1_feed(vif, &call, sizeof call, check_xgkick, &packets) == VIF1_OK && packets == 1 &&
        vu1_pc(vu) == 7 && memcmp(data + 4 * 8, doubled, sizeof doubled) == 0 &&
        data[4 * 9] == 1023 && data[4 * 9 + 1] == 1023 &&
        vu1_run(vu, -1, 0, 0, check_gif, &packets) == VU1_UNKNOWN_INSTRUCTION;
    data[4 * 1023] = 0xffff;
    passed = passed && vu1_run(vu, 0, 0, 0, check_gif, &packets) == VU1_BAD_GIF_PACKET && packets == 1;
    vif1_destroy(vif);
    vu1_destroy(vu);
    return passed && check_float_edges();
}
