/* Functional rendering model matching the timing assumptions in tools/vu_replay.py. */
#include "vu1.h"

#include <float.h>
#include <limits.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

enum { DATA_QWORDS = 1024, MICRO_PAIRS = 2048, MAX_STEPS = 20000, NO_BRANCH = INT_MIN };

enum Upper {
    U_INVALID, U_NOP, U_ADD, U_SUB, U_MADD, U_MSUB, U_MAX, U_MIN, U_MUL,
    U_ITOF, U_FTOI, U_ABS, U_CLIP, U_OPMULA, U_OPMSUB,
};
enum Lower {
    L_INVALID, L_IMMEDIATE,
    L_LQ, L_SQ, L_ILW, L_ISW, L_IADDIU, L_ISUBIU, L_FCAND, L_FCOR, L_FMAND, L_FCGET,
    L_B, L_BAL, L_JR, L_JALR, L_IBEQ, L_IBNE, L_IBLTZ, L_IBGTZ, L_IBLEZ, L_IBGEZ,
    L_IADD, L_ISUB, L_IADDI, L_IAND, L_IOR, L_MOVE, L_MR32, L_LQI, L_SQI, L_LQD, L_SQD,
    L_DIV, L_WAITQ, L_MTIR, L_MFIR, L_ILWR, L_ISWR, L_XTOP, L_XITOP, L_XGKICK,
};
enum { SOURCE_LANE, SOURCE_BROADCAST, SOURCE_I, SOURCE_Q, DEST_ACC = 32, DEST_CLIP };

typedef struct {
    uint8_t op, mask, fs, ft, destination, source, lane, shift;
} UpperOp;

typedef struct {
    uint8_t op, mask, fs, ft, fd, fsf, ftf, end;
    int32_t immediate;
    UpperOp upper;
} Micro;

struct Vu1 {
    uint32_t data[DATA_QWORDS * 4], packet[DATA_QWORDS][4];
    Micro program[MICRO_PAIRS];
    uint32_t vf[32][4], acc[4], i, q, mac, clip;
    uint16_t vi[16], old_value;
    unsigned pc, top, itop, old_index;
    uint64_t clock, q_ready, old_until;
    uint32_t q_pending;
};

static uint32_t read_word(const unsigned char *bytes)
{
    return (uint32_t)bytes[0] | (uint32_t)bytes[1] << 8 |
           (uint32_t)bytes[2] << 16 | (uint32_t)bytes[3] << 24;
}

static int sign_extend(unsigned value, unsigned bits)
{
    unsigned sign = 1u << (bits - 1);
    return (int)(value & (sign - 1)) - (int)(value & sign);
}

static UpperOp decode_upper(uint32_t word)
{
    static const uint8_t broadcast[] = {U_ADD, U_SUB, U_MADD, U_MSUB, U_MAX, U_MIN, U_MUL};
    static const uint8_t scalar[] = {U_MUL, U_MAX, U_MUL, U_MIN, U_ADD, U_MADD, U_ADD, U_MADD,
                                    U_SUB, U_MSUB, U_SUB, U_MSUB};
    static const uint8_t vector[] = {U_ADD, U_MADD, U_MUL, U_MAX, U_SUB, U_MSUB, U_OPMSUB, U_MIN};
    static const uint8_t shift[] = {0, 4, 12, 15};
    UpperOp u = {
        .mask = (word >> 21) & 15, .fs = (word >> 11) & 31, .ft = (word >> 16) & 31,
        .destination = (word >> 6) & 31,
    };
    unsigned fn = word & 63;
    if (fn < 28) {
        u.op = broadcast[fn >> 2];
        u.source = SOURCE_BROADCAST;
        u.lane = fn & 3;
    } else if (fn < 40) {
        u.op = scalar[fn - 28];
        u.source = (fn == 28 || (fn >= 32 && !(fn & 2))) ? SOURCE_Q : SOURCE_I;
    } else if (fn < 48) {
        u.op = vector[fn - 40];
    } else if (fn >= 60) {
        unsigned selector = (((word >> 6) & 31) << 2) | (fn & 3);
        u.destination = DEST_ACC;
        if (selector < 16 || (selector >= 24 && selector < 28)) {
            u.op = broadcast[selector >> 2];
            u.source = SOURCE_BROADCAST;
            u.lane = selector & 3;
        } else if (selector >= 16 && selector < 24) {
            u.op = selector < 20 ? U_ITOF : U_FTOI;
            u.destination = u.ft;
            u.shift = shift[selector & 3];
        } else if (selector == 28 || (selector >= 30 && selector < 40 && selector != 31)) {
            u.op = scalar[selector - 28];
            u.source = (selector == 28 || (selector >= 32 && !(selector & 2))) ? SOURCE_Q : SOURCE_I;
        } else {
            switch (selector) {
            case 29: u.op = U_ABS; u.destination = u.ft; break;
            case 31: u.op = U_CLIP; u.destination = DEST_CLIP; break;
            case 40: case 41: case 42: case 44: case 45:
                u.op = vector[selector - 40];
                break;
            case 46: u.op = U_OPMULA; break;
            case 47: u.op = U_NOP; break;
            }
        }
    }
    if (u.op == U_OPMULA || u.op == U_OPMSUB)
        u.mask = 14;
    return u;
}

static Micro decode(uint32_t lower, uint32_t upper)
{
    static const uint8_t normal[] = {
        [0x00]=L_LQ, [0x01]=L_SQ, [0x04]=L_ILW, [0x05]=L_ISW,
        [0x08]=L_IADDIU, [0x09]=L_ISUBIU, [0x12]=L_FCAND, [0x13]=L_FCOR,
        [0x1a]=L_FMAND, [0x1c]=L_FCGET, [0x20]=L_B, [0x21]=L_BAL, [0x24]=L_JR, [0x25]=L_JALR,
        [0x28]=L_IBEQ, [0x29]=L_IBNE, [0x2c]=L_IBLTZ, [0x2d]=L_IBGTZ, [0x2e]=L_IBLEZ, [0x2f]=L_IBGEZ,
    };
    static const uint8_t integer[] = {L_IADD, L_ISUB, L_IADDI, L_INVALID, L_IAND, L_IOR};
    static const uint8_t special[128] = {
        [48]=L_MOVE, [49]=L_MR32, [52]=L_LQI, [53]=L_SQI, [54]=L_LQD, [55]=L_SQD,
        [56]=L_DIV, [59]=L_WAITQ, [60]=L_MTIR, [61]=L_MFIR, [62]=L_ILWR, [63]=L_ISWR,
        [104]=L_XTOP, [105]=L_XITOP, [108]=L_XGKICK,
    };
    Micro m = {
        .mask = (lower >> 21) & 15, .fs = (lower >> 11) & 31, .ft = (lower >> 16) & 31,
        .fd = (lower >> 6) & 15, .fsf = (lower >> 21) & 3, .ftf = (lower >> 23) & 3,
        .end = (upper >> 30) & 1, .upper = decode_upper(upper),
    };
    unsigned kind = lower >> 25, fn = lower & 63;
    if (upper >> 31) {
        m.op = L_IMMEDIATE;
        memcpy(&m.immediate, &lower, sizeof lower);
    } else if (kind < sizeof normal) {
        m.op = normal[kind];
        if (m.op == L_IADDIU || m.op == L_ISUBIU)
            m.immediate = ((lower >> 10) & 0x7800) | (lower & 0x7ff);
        else if (m.op == L_FCAND || m.op == L_FCOR)
            m.immediate = lower & 0xffffff;
        else
            m.immediate = sign_extend(lower, 11);
    } else if (kind == 0x40) {
        if (fn >= 60)
            m.op = special[(((lower >> 6) & 31) << 2) | (fn & 3)];
        else if (fn >= 48 && fn < 48 + sizeof integer)
            m.op = integer[fn - 48];
        if (m.op == L_IADDI)
            m.immediate = sign_extend(lower >> 6, 5);
    }
    return m;
}

Vu1 *vu1_create(void)
{
    Vu1 *vu = calloc(1, sizeof *vu);
    if (vu)
        vu->vf[0][3] = 0x3f800000;
    return vu;
}

void vu1_destroy(Vu1 *vu) { free(vu); }
uint32_t *vu1_data(Vu1 *vu) { return vu->data; }
unsigned vu1_pc(const Vu1 *vu) { return vu->pc; }

enum Vu1Status vu1_upload(Vu1 *vu, unsigned address, const void *data, size_t size)
{
    if (size % 8 || size > MICRO_PAIRS * 8)
        return VU1_BAD_UPLOAD;
    const unsigned char *bytes = data;
    for (size_t i = 0; i < size; i += 8, address++)
        vu->program[address & (MICRO_PAIRS - 1)] = decode(read_word(bytes + i), read_word(bytes + i + 4));
    return VU1_OK;
}

static float from_bits(uint32_t bits)
{
    unsigned exponent = bits & 0x7f800000;
    if (!exponent)
        bits &= 0x80000000;
    else if (exponent == 0x7f800000)
        bits = (bits & 0x80000000) | 0x7f7fffff;
    float result;
    memcpy(&result, &bits, sizeof result);
    return result;
}

static uint32_t float_bits(float value)
{
    uint32_t bits;
    memcpy(&bits, &value, sizeof bits);
    return bits;
}

static uint32_t to_bits(double value)
{
    if (value > FLT_MAX)
        value = FLT_MAX;
    else if (value < -FLT_MAX)
        value = -FLT_MAX;
    return float_bits((float)value);
}

static int ordinary_float(uint32_t bits)
{
    uint32_t magnitude = bits & 0x7fffffffu;
    return magnitude > 0x00800000u && magnitude < 0x7f7fffffu;
}

static uint32_t fast_product(float a, float b)
{
    uint32_t bits = float_bits(a * b);
    return ordinary_float(bits) || a == 0.0f || b == 0.0f ? bits : UINT32_MAX;
}

static float mul_rounded(float a, float b)
{
    uint32_t bits = fast_product(a, b);
    return from_bits(bits == UINT32_MAX ? to_bits((double)a * b) : bits);
}

static uint32_t fast_sum(float a, float b, int subtract)
{
    uint32_t bits = float_bits(subtract ? a - b : a + b);
    if (ordinary_float(bits))
        return bits;
    /* Equal and opposite operands prove an exact zero even when the hardware
     * flushes underflow. All other range edges use the wide calculation. */
    if ((bits & 0x7fffffffu) == 0 && (subtract ? a == b : a == -b))
        return bits;
    return UINT32_MAX;
}

static uint32_t fast_upper(const Vu1 *vu, const UpperOp *op, unsigned lane,
                           float a, float b, const uint32_t *source, const uint32_t *other)
{
    switch (op->op) {
    case U_ADD: return fast_sum(a, b, 0);
    case U_SUB: return fast_sum(a, b, 1);
    case U_MUL: return fast_product(a, b);
    case U_MAX: return float_bits(b > a ? b : a);
    case U_MIN: return float_bits(b < a ? b : a);
    case U_MADD: return fast_sum(from_bits(vu->acc[lane]), mul_rounded(a, b), 0);
    case U_MSUB: return fast_sum(from_bits(vu->acc[lane]), mul_rounded(a, b), 1);
    case U_OPMULA:
        return fast_product(from_bits(source[(lane + 1) % 3]), from_bits(other[(lane + 2) % 3]));
    case U_OPMSUB:
        return fast_sum(from_bits(vu->acc[lane]),
                        mul_rounded(from_bits(source[(lane + 1) % 3]), from_bits(other[(lane + 2) % 3])), 1);
    default: return UINT32_MAX;
    }
}

static void eval_upper(const Vu1 *vu, const UpperOp *op, uint32_t values[4], uint32_t *flags)
{
    const uint32_t *source = vu->vf[op->fs], *other = vu->vf[op->ft];
    if (op->op == U_NOP)
        return;
    if (op->op == U_CLIP) {
        float limit = fabsf(from_bits(other[3]));
        unsigned clip = 0;
        for (unsigned lane = 0; lane < 3; lane++) {
            float v = from_bits(source[lane]);
            clip |= (unsigned)(v > limit) << (2 * lane);
            clip |= (unsigned)(v < -limit) << (2 * lane + 1);
        }
        values[0] = ((vu->clip << 6) | clip) & 0xffffff;
        return;
    }
    int mac = (op->op >= U_ADD && op->op <= U_MSUB) || op->op == U_MUL ||
              op->op == U_OPMULA || op->op == U_OPMSUB;
    for (unsigned lane = 0; lane < 4; lane++) {
        unsigned flag = 8 >> lane;
        if (!(op->mask & flag))
            continue;
        uint32_t raw = source[lane];
        if (op->op == U_ITOF) {
            int32_t integral;
            memcpy(&integral, &raw, sizeof integral);
            values[lane] = float_bits((float)integral / (1u << op->shift));
            continue;
        }
        if (op->op == U_FTOI) {
            float scaled = from_bits(raw) * (1u << op->shift);
            values[lane] = scaled >= 2147483648.0f ? INT32_MAX :
                           scaled < -2147483648.0f ? (uint32_t)INT32_MIN : (uint32_t)(int32_t)scaled;
            continue;
        }
        if (op->op == U_ABS) {
            values[lane] = raw & 0x7fffffff;
            continue;
        }
        uint32_t scalar = op->source == SOURCE_I ? vu->i : op->source == SOURCE_Q ? vu->q :
                          other[op->source == SOURCE_BROADCAST ? op->lane : lane];
        float af = from_bits(raw), bf = from_bits(scalar);
        uint32_t fast = fast_upper(vu, op, lane, af, bf, source, other);
        if (fast != UINT32_MAX) {
            values[lane] = fast;
            if (mac) {
                *flags &= ~(flag * 0x1111);
                if ((fast & 0x7fffffffu) == 0) *flags |= flag;
                if (fast & 0x80000000) *flags |= flag << 4;
            }
            continue;
        }
        double a = af, b = bf, result = 0;
        switch (op->op) {
        case U_ADD: result = a + b; break;
        case U_SUB: result = a - b; break;
        case U_MUL: result = a * b; break;
        case U_MAX: result = b > a ? b : a; break;
        case U_MIN: result = b < a ? b : a; break;
        case U_MADD: result = (double)from_bits(vu->acc[lane]) + from_bits(to_bits(a * b)); break;
        case U_MSUB: result = (double)from_bits(vu->acc[lane]) - from_bits(to_bits(a * b)); break;
        case U_OPMULA: case U_OPMSUB:
            result = (double)from_bits(source[(lane + 1) % 3]) * from_bits(other[(lane + 2) % 3]);
            if (op->op == U_OPMSUB)
                result = (double)from_bits(vu->acc[lane]) - from_bits(to_bits(result));
            break;
        }
        uint32_t bits = to_bits(result);
        values[lane] = bits;
        if (mac) {
            *flags &= ~(flag * 0x1111);
            if (!(bits & 0x7f800000)) *flags |= flag;
            if (bits & 0x80000000) *flags |= flag << 4;
            if (result != 0.0 && fabs(result) < FLT_MIN) *flags |= flag << 8;
            if (fabs(result) > FLT_MAX) *flags |= flag << 12;
        }
    }
}

static void write_integer(Vu1 *vu, unsigned index, uint32_t value, int delay)
{
    if (!index)
        return;
    if (delay) {
        if (vu->old_index != index || vu->clock > vu->old_until)
            vu->old_value = vu->vi[index];
        vu->old_index = index;
        vu->old_until = vu->clock + 1;
    }
    vu->vi[index] = (uint16_t)value;
}

static int branch_target(Vu1 *vu, const Micro *op, unsigned is, unsigned it)
{
    unsigned s = vu->vi[is], t = vu->vi[it];
    if (op->op == L_BAL || op->op == L_JALR)
        write_integer(vu, it, vu->pc + 2, 0);
    if (op->op == L_JR || op->op == L_JALR)
        return (int)s;
    if (vu->clock <= vu->old_until) {
        if (is == vu->old_index) s = vu->old_value;
        if (it == vu->old_index) t = vu->old_value;
    }
    int comparison = sign_extend(s, 16);
    int target = (int)vu->pc + 1 + op->immediate;
    switch (op->op) {
    case L_B: case L_BAL: return target;
    case L_IBEQ: return s == t ? target : NO_BRANCH;
    case L_IBNE: return s != t ? target : NO_BRANCH;
    case L_IBLTZ: return comparison < 0 ? target : NO_BRANCH;
    case L_IBGTZ: return comparison > 0 ? target : NO_BRANCH;
    case L_IBLEZ: return comparison <= 0 ? target : NO_BRANCH;
    case L_IBGEZ: return comparison >= 0 ? target : NO_BRANCH;
    default: return NO_BRANCH;
    }
}

static enum Vu1Status kick(Vu1 *vu, unsigned address, Vu1Gif gif, void *user)
{
    size_t total = 0;
    for (unsigned tags = 0; tags < 512; tags++) {
        const uint32_t *tag = vu->data + 4 * (address & (DATA_QWORDS - 1));
        unsigned loops = tag[0] & 0x7fff, nreg = tag[1] >> 28, format = (tag[1] >> 26) & 3;
        unsigned writes = loops * (nreg ? nreg : 16);
        unsigned payload = format == 0 ? writes : format == 1 ? (writes + 1) / 2 : loops;
        if (payload >= DATA_QWORDS - total)
            return VU1_BAD_GIF_PACKET;
        for (unsigned i = 0; i <= payload; i++, address++, total++)
            memcpy(vu->packet[total], vu->data + 4 * (address & (DATA_QWORDS - 1)), 16);
        if (tag[0] & 0x8000)
            return !gif || gif(user, vu->packet, total * 16) ? VU1_OK : VU1_GIF_REJECTED;
    }
    return VU1_BAD_GIF_PACKET;
}

static void complete_q(Vu1 *vu)
{
    if (vu->q_ready) {
        if (vu->clock < vu->q_ready)
            vu->clock = vu->q_ready;
        vu->q = vu->q_pending;
        vu->q_ready = 0;
    }
}

static void load_store_vector(Vu1 *vu, const Micro *op, unsigned is, unsigned it)
{
    int load = op->op == L_LQ || op->op == L_LQI || op->op == L_LQD;
    unsigned index = load ? is : it;
    unsigned address = vu->vi[index];
    if (op->op == L_LQD || op->op == L_SQD) {
        if (index)
            write_integer(vu, index, --address, 1);
    } else if (op->op == L_LQI || op->op == L_SQI) {
        write_integer(vu, index, address + 1, 1);
    } else {
        address += (unsigned)op->immediate;
    }
    uint32_t *entry = vu->data + 4 * (address & (DATA_QWORDS - 1));
    uint32_t *vf = vu->vf[load ? op->ft : op->fs];
    if (load && !op->ft)
        return;
    for (unsigned i = 0; i < 4; i++) {
        if (op->mask & (8 >> i)) {
            if (load)
                vf[i] = entry[i];
            else
                entry[i] = vf[i];
        }
    }
}

static enum Vu1Status eval_lower(Vu1 *vu, const Micro *op, int *branch, Vu1Gif gif, void *user)
{
    unsigned is = op->fs & 15, it = op->ft & 15;
    unsigned s = vu->vi[is], t = vu->vi[it];
    if (op->op >= L_B && op->op <= L_IBGEZ) {
        *branch = branch_target(vu, op, is, it);
        return VU1_OK;
    }
    switch (op->op) {
    case L_IMMEDIATE: vu->i = (uint32_t)op->immediate; break;
    case L_IADDI: case L_IADDIU: write_integer(vu, it, s + (unsigned)op->immediate, 1); break;
    case L_ISUBIU: write_integer(vu, it, s - (unsigned)op->immediate, 1); break;
    case L_IADD: write_integer(vu, op->fd, s + t, 1); break;
    case L_ISUB: write_integer(vu, op->fd, s - t, 1); break;
    case L_IAND: write_integer(vu, op->fd, s & t, 1); break;
    case L_IOR: write_integer(vu, op->fd, s | t, 1); break;
    case L_LQ: case L_LQI: case L_LQD: case L_SQ: case L_SQI: case L_SQD:
        load_store_vector(vu, op, is, it);
        break;
    case L_ILW: case L_ILWR: case L_ISW: case L_ISWR: {
        uint32_t *words = vu->data + 4 * ((s + (unsigned)op->immediate) & (DATA_QWORDS - 1));
        for (unsigned lane = 0; lane < 4; lane++) {
            if (!(op->mask & (8 >> lane)))
                continue;
            if (op->op == L_ILW || op->op == L_ILWR)
                write_integer(vu, it, words[lane], 0);
            else
                words[lane] = t;
        }
        break;
    }
    case L_MOVE: case L_MR32: case L_MFIR: {
        uint32_t source[4];
        memcpy(source, vu->vf[op->fs], sizeof source);
        if (op->ft) {
            for (unsigned lane = 0; lane < 4; lane++)
                if (op->mask & (8 >> lane))
                    vu->vf[op->ft][lane] = op->op == L_MFIR ? (uint32_t)sign_extend(s, 16) :
                                           source[(lane + (op->op == L_MR32)) & 3];
        }
        break;
    }
    case L_MTIR: write_integer(vu, it, vu->vf[op->fs][op->fsf], 1); break;
    case L_XTOP: write_integer(vu, it, vu->top, 0); break;
    case L_XITOP: write_integer(vu, it, vu->itop, 0); break;
    case L_FMAND: write_integer(vu, it, s & vu->mac, 0); break;
    case L_FCAND: write_integer(vu, 1, !!(vu->clip & (unsigned)op->immediate), 0); break;
    case L_FCOR: write_integer(vu, 1, (vu->clip | (unsigned)op->immediate) == 0xffffff, 0); break;
    case L_FCGET: write_integer(vu, it, vu->clip & 0xfff, 0); break;
    case L_DIV: {
        complete_q(vu);
        float num = from_bits(vu->vf[op->fs][op->fsf]);
        float denom = from_bits(vu->vf[op->ft][op->ftf]);
        if (!denom) {
            vu->q_pending = signbit(num) != signbit(denom) ? 0xff7fffffu : 0x7f7fffffu;
        } else {
            uint32_t bits = float_bits(num / denom);
            vu->q_pending = (ordinary_float(bits) || num == 0.0f) ? bits : to_bits((double)num / denom);
        }
        vu->q_ready = vu->clock + 7;
        break;
    }
    case L_WAITQ: complete_q(vu); break;
    case L_XGKICK: return kick(vu, s, gif, user);
    default: return VU1_UNKNOWN_INSTRUCTION;
    }
    return VU1_OK;
}

static enum Vu1Status run_program(Vu1 *vu, int start, unsigned top, unsigned itop, Vu1Gif gif, void *user)
{
    if (start >= 0)
        vu->pc = (unsigned)start & (MICRO_PAIRS - 1);
    vu->top = top;
    vu->itop = itop;
    int branch = NO_BRANCH, stop = 0;
    for (unsigned count = 0; count < MAX_STEPS; count++) {
        const Micro *op = &vu->program[vu->pc];
        if (op->op == L_INVALID || op->upper.op == U_INVALID)
            return VU1_UNKNOWN_INSTRUCTION;
        if (vu->q_ready && vu->clock >= vu->q_ready)
            complete_q(vu);
        uint32_t values[4], mac = vu->mac;
        eval_upper(vu, &op->upper, values, &mac);
        int next_branch = NO_BRANCH;
        enum Vu1Status status = eval_lower(vu, op, &next_branch, gif, user);
        if (status != VU1_OK)
            return status;
        unsigned dest = op->upper.destination;
        if (op->upper.op == U_CLIP) {
            vu->clip = values[0];
        } else if (op->upper.op != U_NOP && dest != 0) {
            uint32_t *vector = dest == DEST_ACC ? vu->acc : vu->vf[dest];
            for (unsigned lane = 0; lane < 4; lane++)
                if (op->upper.mask & (8 >> lane))
                    vector[lane] = values[lane];
        }
        vu->mac = mac;
        vu->clock++;
        vu->pc = (branch == NO_BRANCH ? vu->pc + 1 : (unsigned)branch) & (MICRO_PAIRS - 1);
        if (stop)
            return VU1_OK;
        stop = op->end;
        branch = next_branch;
    }
    return VU1_STEP_LIMIT;
}

#ifdef __PSP__
static uint32_t read_fcsr(void)
{
    uint32_t value;
    __asm__ volatile("cfc1 %0, $31" : "=r"(value));
    return value;
}

static void write_fcsr(uint32_t value)
{
    __asm__ volatile("ctc1 %0, $31" :: "r"(value) : "memory");
}

struct PspGif {
    Vu1Gif call;
    void *user;
    uint32_t guest_fcsr;
};

static int with_guest_fcsr(void *user, const void *data, size_t size)
{
    const struct PspGif *bridge = user;
    uint32_t vu_fcsr = read_fcsr();
    write_fcsr(bridge->guest_fcsr);
    int accepted = bridge->call(bridge->user, data, size);
    write_fcsr(vu_fcsr);
    return accepted;
}
#endif

enum Vu1Status vu1_run(Vu1 *vu, int start, unsigned top, unsigned itop, Vu1Gif gif, void *user)
{
#ifdef __PSP__
    /* The old software double-to-float conversion rounds to nearest. The
     * translated EE code and the GIF receiver use their own PSP FPU mode. */
    uint32_t guest_fcsr = read_fcsr();
    struct PspGif bridge = {gif, user, guest_fcsr};
    write_fcsr(guest_fcsr & ~3u);
    enum Vu1Status status = run_program(vu, start, top, itop, gif ? with_guest_fcsr : NULL, &bridge);
    write_fcsr(guest_fcsr);
    return status;
#else
    return run_program(vu, start, top, itop, gif, user);
#endif
}
