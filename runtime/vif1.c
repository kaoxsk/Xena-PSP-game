/* Decode the VIF1 input stream and send DIRECT and XGKICK data to the GIF consumer. */
#include "vif1.h"

#include <stdlib.h>
#include <string.h>

struct Vif1 {
    Vu1 *vu;
    unsigned command, immediate, count;
    unsigned cycle_length, write_length, mode, base, offset, tops, itops, alternate;
    uint32_t mask, row[4], col[4];
    size_t remaining, buffered;
    unsigned char payload[4096];
    enum Vu1Status vu_status;
    int skip_execution;
};

struct GifOutput {
    Vif1Gif call;
    void *user;
};

static uint32_t read_le(const unsigned char *bytes, unsigned size)
{
    uint32_t word = 0;
    for (unsigned i = 0; i < size; i++)
        word |= (uint32_t)bytes[i] << (8 * i);
    return word;
}

static uint32_t expand(const unsigned char *bytes, unsigned width, int unsigned_data)
{
    uint32_t value = read_le(bytes, width);
    if (!unsigned_data && width < 4) {
        uint32_t sign = 1u << (8 * width - 1);
        value = (value ^ sign) - sign;
    }
    return value;
}

static int write_xgkick(void *user, const void *data, size_t size)
{
    struct GifOutput *out = user;
    return !out->call || out->call(out->user, 1, data, size);
}

Vif1 *vif1_create(Vu1 *vu)
{
    if (!vu)
        return NULL;
    Vif1 *vif = calloc(1, sizeof *vif);
    if (vif) {
        vif->vu = vu;
        vif->cycle_length = vif->write_length = 1;
    }
    return vif;
}

void vif1_destroy(Vif1 *vif) { free(vif); }
void vif1_set_program_execution(Vif1 *vif, int enabled) { vif->skip_execution = !enabled; }
unsigned vif1_command(const Vif1 *vif) { return vif->command; }
enum Vu1Status vif1_vu_status(const Vif1 *vif) { return vif->vu_status; }

static int direct(unsigned command) { return command == 0x50 || command == 0x51; }

static enum Vif1Status start_command(Vif1 *vif, uint32_t word, struct GifOutput *out)
{
    unsigned command = vif->command = (word >> 24) & 0x7f;
    unsigned immediate = vif->immediate = word & 0xffff;
    unsigned count = (word >> 16) & 255;
    vif->count = count ? count : 256;
    vif->buffered = 0;
    if (command >= 0x60) {
        unsigned components = ((command >> 2) & 3) + 1, width_code = command & 3;
        if (width_code == 3 && components != 4)
            return VIF1_BAD_INPUT;
        unsigned elements = vif->count;
        if (vif->write_length > vif->cycle_length) {
            unsigned full = elements / vif->write_length, tail = elements % vif->write_length;
            elements = full * vif->cycle_length + (tail < vif->cycle_length ? tail : vif->cycle_length);
        }
        unsigned width = width_code == 3 ? 2 : components * (4 >> width_code);
        vif->remaining = (elements * width + 3) & ~3u;
        return VIF1_OK;
    }
    switch (command) {
    case 0: case 6: case 7: case 0x10: case 0x11: case 0x13: break;
    case 1:
        vif->cycle_length = immediate & 255;
        vif->write_length = immediate >> 8 ? immediate >> 8 : 256;
        break;
    case 2:
        vif->offset = immediate & 1023;
        vif->tops = vif->base;
        vif->alternate = 0;
        break;
    case 3: vif->base = immediate & 1023; break;
    case 4: vif->itops = immediate & 1023; break;
    case 5: vif->mode = immediate & 3; break;
    case 0x14: case 0x15: case 0x17: {
        unsigned top = vif->tops & 1023;
        vif->alternate ^= 1;
        vif->tops = vif->base + (vif->alternate ? vif->offset : 0);
        if (vif->skip_execution)
            break;
        vif->vu_status = vu1_run(vif->vu, command == 0x17 ? -1 : (int)immediate, top,
                                  vif->itops, write_xgkick, out);
        if (vif->vu_status != VU1_OK)
            return VIF1_MICROPROGRAM;
        break;
    }
    case 0x20: vif->remaining = 4; break;
    case 0x30: case 0x31: vif->remaining = 16; break;
    case 0x4a: vif->remaining = 8 * vif->count; break;
    case 0x50: case 0x51: vif->remaining = 16 * (immediate ? immediate : 65536); break;
    default: return VIF1_UNKNOWN_COMMAND;
    }
    return VIF1_OK;
}

static void unpack(Vif1 *vif)
{
    unsigned address = (vif->immediate & 1023) + (vif->immediate & 0x8000 ? vif->tops : 0);
    int unsigned_data = !!(vif->immediate & 0x4000);
    unsigned components = ((vif->command >> 2) & 3) + 1, width_code = vif->command & 3;
    unsigned width = 4 >> width_code;
    uint32_t *memory = vu1_data(vif->vu);
    size_t pos = 0;
    for (unsigned index = 0; index < vif->count; index++, address++) {
        unsigned cycle = index % vif->write_length, mode = vif->mode;
        uint32_t values[4];
        if (vif->write_length > vif->cycle_length && cycle >= vif->cycle_length) {
            memcpy(values, vif->row, sizeof values);
            mode = 0;
        } else if (width_code == 3) {
            uint32_t bits = read_le(vif->payload + pos, 2);
            pos += 2;
            for (unsigned lane = 0; lane < 3; lane++)
                values[lane] = ((bits >> (5 * lane)) & 31) << 3;
            values[3] = bits & 0x8000 ? 128 : 0;
            mode = 0;
        } else {
            for (unsigned lane = 0; lane < 4; lane++) {
                size_t source = pos + (components < 3 ? lane % components : lane) * width;
                values[lane] = source + width <= vif->buffered ?
                               expand(vif->payload + source, width, unsigned_data) : 0;
            }
            pos += components * width;
        }
        uint32_t *entry = memory + 4 * (address & 1023);
        unsigned row_index = cycle < 3 ? cycle : 3;
        for (unsigned lane = 0; lane < 4; lane++) {
            unsigned select = vif->command & 0x10 ? (vif->mask >> (8 * row_index + 2 * lane)) & 3 : 0;
            uint32_t value = values[lane];
            switch (select) {
            case 0:
                if (mode == 1 || mode == 2) value += vif->row[lane];
                if (mode >= 2) vif->row[lane] = value;
                break;
            case 1: value = vif->row[lane]; break;
            case 2: value = vif->col[row_index]; break;
            case 3: continue;
            }
            entry[lane] = value;
        }
        if (vif->write_length <= vif->cycle_length && cycle == vif->write_length - 1)
            address += vif->cycle_length - vif->write_length;
    }
}

static enum Vif1Status finish_payload(Vif1 *vif)
{
    switch (vif->command) {
    case 0x20: vif->mask = read_le(vif->payload, 4); break;
    case 0x30: case 0x31: {
        uint32_t *target = vif->command == 0x30 ? vif->row : vif->col;
        for (unsigned lane = 0; lane < 4; lane++)
            target[lane] = read_le(vif->payload + 4 * lane, 4);
        break;
    }
    case 0x4a:
        vif->vu_status = vu1_upload(vif->vu, vif->immediate & 2047, vif->payload, vif->buffered);
        if (vif->vu_status != VU1_OK)
            return VIF1_MICROPROGRAM;
        break;
    default:
        if (vif->command >= 0x60)
            unpack(vif);
    }
    return VIF1_OK;
}

enum Vif1Status vif1_feed(Vif1 *vif, const void *data, size_t size, Vif1Gif gif, void *user)
{
    if (size % 4)
        return VIF1_BAD_INPUT;
    const unsigned char *bytes = data;
    struct GifOutput output = {gif, user};
    while (size) {
        enum Vif1Status status;
        if (!vif->remaining) {
            status = start_command(vif, read_le(bytes, 4), &output);
            bytes += 4;
            size -= 4;
            if (status)
                return status;
            if (vif->remaining || vif->command < 0x60)
                continue;
        } else {
            size_t amount = size < vif->remaining ? size : vif->remaining;
            if (direct(vif->command)) {
                if (gif && !gif(user, 2, bytes, amount))
                    return VIF1_GIF_REJECTED;
            } else {
                if (amount > sizeof vif->payload - vif->buffered)
                    return VIF1_BAD_INPUT;
                memcpy(vif->payload + vif->buffered, bytes, amount);
                vif->buffered += amount;
            }
            bytes += amount;
            size -= amount;
            vif->remaining -= amount;
            if (vif->remaining || direct(vif->command))
                continue;
        }
        status = finish_payload(vif);
        if (status)
            return status;
    }
    return VIF1_OK;
}
