"""Functional VU1 replay for investigating GS output captured from the host runtime."""
from collections import Counter
from functools import lru_cache
import math
import struct

from ps2rc.vu.micro_gen_isa import BRANCHES, decode_program

from gs_trace import GifDecoder

U32 = struct.Struct("<I")
F32 = struct.Struct("<f")
QW = struct.Struct("<4I")
MASK32 = 0xFFFFFFFF
MAX_FLOAT = F32.unpack(U32.pack(0x7F7FFFFF))[0]


def signed(value, bits=32):
    sign = 1 << (bits - 1)
    value &= (sign << 1) - 1
    return (value ^ sign) - sign


@lru_cache(maxsize=32768)
def as_float(bits):
    exp = bits & 0x7F800000
    if not exp:
        return -0.0 if bits >> 31 else 0.0
    if exp == 0x7F800000:
        bits = (bits & 0x80000000) | 0x7F7FFFFF
    return F32.unpack(U32.pack(bits))[0]


def as_bits(value):
    return U32.unpack(F32.pack(max(-MAX_FLOAT, min(MAX_FLOAT, value))))[0]


LANES = tuple(tuple(lane for lane in range(4) if mask & (8 >> lane)) for mask in range(16))


def lanes(mask):
    return LANES[mask]


class VectorUnit:
    def __init__(self, sink):
        self.mem = [[0] * 4 for _ in range(1024)]
        self.code = [None] * 2048
        self.vf = [[0] * 4 for _ in range(32)]
        self.vf[0][3] = 0x3F800000
        self.vi = [0] * 16
        self.acc = [0] * 4
        self.i = self.q = self.mac = self.clip = 0
        self.pending_q = None
        self.vi_before = None
        self.clock = 0
        self.pc = 0
        self.top = self.itop = 0
        self.gif = GifDecoder(sink, 1)
        self.commands = Counter()
        self.kick_sizes = Counter()

    def upload(self, address, payload):
        for offset, op in enumerate(decode_program(payload)):
            self.code[(address + offset) & 0x7FF] = op

    def upper(self, op):
        base = op.base
        if base == "NOP":
            return None
        source = self.vf[op.fs]
        other = self.vf[op.ft]
        if base == "CLIP":
            clip = 0
            limit = abs(as_float(other[3]))
            for lane in range(3):
                v = as_float(source[lane])
                clip |= int(v > limit) << (2 * lane)
                clip |= int(v < -limit) << (2 * lane + 1)
            return ("clip", ((self.clip << 6) | clip) & 0xFFFFFF)

        result = []
        mac = self.mac
        sets_mac = op.sets_mac()
        for lane in lanes(14 if base in ("OPMULA", "OPMSUB") else op.dest):
            a_raw = source[lane]
            if base == "ITOF":
                bits = as_bits(signed(a_raw) / (1 << op.shift))
            elif base == "FTOI":
                a = as_float(a_raw)
                bits = math.trunc(max(-2147483648, min(2147483647, a * (1 << op.shift)))) & MASK32
            elif base == "ABS":
                bits = a_raw & 0x7FFFFFFF
            else:
                a = as_float(a_raw)
                scalar = self.i if op.src2 == "i" else self.q if op.src2 == "q" else other[op.bc if op.bc >= 0 else lane]
                b = as_float(scalar)
                if base == "ADD":
                    value = a + b
                elif base == "SUB":
                    value = a - b
                elif base == "MUL":
                    value = a * b
                elif base == "MADD":
                    value = as_float(self.acc[lane]) + as_float(as_bits(a * b))
                elif base == "MSUB":
                    value = as_float(self.acc[lane]) - as_float(as_bits(a * b))
                elif base == "MAX":
                    value = max(a, b)
                elif base == "MINI":
                    value = min(a, b)
                elif base in ("OPMULA", "OPMSUB"):
                    a_lane, b_lane = (lane + 1) % 3, (lane + 2) % 3
                    value = as_float(source[a_lane]) * as_float(other[b_lane])
                    if base == "OPMSUB":
                        # OPMSUB uses the same lane ordering as OPMULA.
                        value = as_float(self.acc[lane]) - as_float(as_bits(value))
                else:
                    raise ValueError(f"Unsupported VU upper opcode {op.name}")
                bits = as_bits(value)
                if sets_mac:
                    flag = 8 >> lane
                    mac &= ~(flag * 0x1111)
                    if bits & 0x80000000:
                        mac |= flag << 4
                    if not bits & 0x7F800000:
                        mac |= flag
                    if value and abs(value) < 2 ** -126:
                        mac |= flag << 8
                    if abs(value) > MAX_FLOAT:
                        mac |= flag << 12
            result.append((lane, bits))
        destination = self.acc if op.writes_acc() else self.vf[op.ft if base in ("ITOF", "FTOI", "ABS") else op.fd]
        return ("vector", (destination, result, mac if sets_mac else None))

    def integer(self, reg, value, branch_latency=False):
        if not reg:
            return
        if branch_latency:
            old = self.vi[reg]
            if self.vi_before and self.vi_before[:1] == (reg,) and self.clock <= self.vi_before[2]:
                old = self.vi_before[1]
            self.vi_before = (reg, old, self.clock + 1)
        self.vi[reg] = value & 0xFFFF

    def lower(self, frame, op, pc):
        name = op.name
        is_, it, id_ = op.is_ & 15, op.it & 15, op.id_ & 15
        s, t = self.vi[is_], self.vi[it]
        if name in BRANCHES:
            if self.vi_before and self.clock <= self.vi_before[2]:
                old_reg, old_value, _ = self.vi_before
                if is_ == old_reg and name not in ("JR", "JALR"):
                    s = old_value
                if it == old_reg:
                    t = old_value
            if name in ("BAL", "JALR"):
                self.integer(it, pc + 2)
            if name in ("JR", "JALR"):
                return s
            if (name in ("B", "BAL") or (name == "IBEQ" and s == t) or (name == "IBNE" and s != t) or
                (name == "IBGEZ" and signed(s, 16) >= 0) or (name == "IBGTZ" and signed(s, 16) > 0) or
                (name == "IBLTZ" and signed(s, 16) < 0) or (name == "IBLEZ" and signed(s, 16) <= 0)):
                return pc + 1 + op.imm
        elif name in ("IADDI", "IADDIU", "ISUBIU"):
            self.integer(it, s + (-op.imm if name == "ISUBIU" else op.imm), True)
        elif name in ("IADD", "ISUB", "IAND", "IOR"):
            result = {"IADD": s + t, "ISUB": s - t, "IAND": s & t, "IOR": s | t}[name]
            self.integer(id_, result, True)
        elif name in ("LQ", "LQD", "LQI", "SQ", "SQD", "SQI"):
            load = name.startswith("L")
            address = s if load else t
            index_reg = is_ if load else it
            if name.endswith("D") and index_reg:
                address -= 1
                self.integer(index_reg, address, True)
            if name in ("LQ", "SQ"):
                address += op.imm
            if name.endswith("I"):
                self.integer(index_reg, address + 1, True)
            entry = self.mem[address & 0x3FF]
            if load and op.ft:
                for lane in lanes(op.dest):
                    self.vf[op.ft][lane] = entry[lane]
            elif not load:
                for lane in lanes(op.dest):
                    entry[lane] = self.vf[op.fs][lane]
        elif name in ("ILW", "ILWR", "ISW", "ISWR"):
            entry = self.mem[(s + op.imm) & 0x3FF]
            for lane in lanes(op.dest):
                if name.startswith("IL"):
                    self.integer(it, entry[lane])
                else:
                    entry[lane] = t
        elif name in ("MOVE", "MR32", "MFIR"):
            if op.ft:
                source = tuple(self.vf[op.fs])
                for lane in lanes(op.dest):
                    self.vf[op.ft][lane] = signed(s, 16) & MASK32 if name == "MFIR" else source[(lane + (name == "MR32")) & 3]
        elif name == "MTIR":
            self.integer(it, self.vf[op.fs][op.fsf], True)
        elif name in ("XTOP", "XITOP"):
            self.integer(it, self.top if name == "XTOP" else self.itop)
        elif name == "FMAND":
            self.integer(it, s & self.mac)
        elif name == "FCAND":
            self.integer(1, bool(self.clip & op.imm))
        elif name == "FCOR":
            self.integer(1, (self.clip | op.imm) == 0xFFFFFF)
        elif name == "FCGET":
            self.integer(it, self.clip & 0xFFF)
        elif name == "DIV":
            if self.pending_q:
                self.clock = max(self.clock, self.pending_q[0])
                self.q = self.pending_q[1]
            num = as_float(self.vf[op.fs][op.fsf])
            denom = as_float(self.vf[op.ft][op.ftf])
            quotient = num / denom if denom else math.copysign(MAX_FLOAT, math.copysign(1.0, num) * math.copysign(1.0, denom))
            self.pending_q = (self.clock + 7, as_bits(quotient))
        elif name == "WAITQ":
            if self.pending_q:
                self.clock = max(self.clock, self.pending_q[0])
                self.q = self.pending_q[1]
                self.pending_q = None
        elif name == "XGKICK":
            self.kick(frame, s)
        else:
            raise ValueError(f"Unsupported VU lower opcode {name}")
        return None

    def kick(self, frame, address):
        start = address
        packet = bytearray()
        for _ in range(512):
            header = self.mem[address & 0x3FF]
            low = header[0] | (header[1] << 32)
            loops = low & 0x7FFF
            nreg = ((low >> 60) & 15) or 16
            mode = (low >> 58) & 3
            words = loops * nreg
            size = words if mode == 0 else (words + 1) // 2 if mode == 1 else loops
            if len(packet) + (size + 1) * 16 > 16384:
                raise ValueError(f"Invalid XGKICK data at VU address {start:#x}")
            for i in range(size + 1):
                packet.extend(QW.pack(*self.mem[(address + i) & 0x3FF]))
            if low & 0x8000:
                self.gif.feed(frame, packet)
                self.kick_sizes[len(packet)] += 1
                return
            address += size + 1
        raise ValueError(f"No EOP in XGKICK data at VU address {start:#x}")

    def run(self, frame, start=None):
        if start is not None:
            self.pc = start & 0x7FF
        branch = None
        stop = False
        for _ in range(20000):
            pc = self.pc
            m = self.code[pc]
            if m is None or m.unknown:
                raise ValueError(f"Missing or unknown VU microcode at {pc:#x}")
            if self.pending_q and self.clock >= self.pending_q[0]:
                self.q = self.pending_q[1]
                self.pending_q = None
            upper = self.upper(m.up)
            next_branch = None
            if m.lo:
                self.commands[m.lo.name] += 1
                next_branch = self.lower(frame, m.lo, pc)
            else:
                self.i = m.lower
            if upper and upper[0] == "clip":
                self.clip = upper[1]
            elif upper:
                destination, result, mac = upper[1]
                if destination is not self.vf[0]:
                    for lane, value in result:
                        destination[lane] = value
                if mac is not None:
                    self.mac = mac
            self.clock += 1
            self.pc = (branch if branch is not None else pc + 1) & 0x7FF
            if stop:
                return
            stop = m.ebit
            branch = next_branch
        raise ValueError(f"VU microcode exceeded the step limit at {self.pc:#x}")


class VectorReplay:
    def __init__(self, sink, through_frame=None):
        self.sink = sink
        self.vu = VectorUnit(sink)
        self.through_frame = through_frame
        self.base = self.offset = self.tops = self.itops = 0
        self.alt_buffer = False
        self.cl = self.wl = 1
        self.mode = self.mask = 0
        self.row = [0] * 4
        self.col = [0] * 4

    def register(self, *args):
        self.sink.register(*args)

    def image(self, *args):
        self.sink.image(*args)

    def privileged(self, *args):
        self.sink.privileged(*args)

    def end_frame(self, frame):
        self.sink.end_frame(frame)

    def vif(self, frame, cmd, count, imm):
        self.sink.vif(frame, cmd, count, imm)
        if self.through_frame is not None and frame > self.through_frame:
            return
        if cmd == 1:
            self.cl, self.wl = imm & 0xFF, (imm >> 8) or 256
        elif cmd == 2:
            self.offset = imm & 0x3FF
            self.tops = self.base
            self.alt_buffer = False
        elif cmd == 3:
            self.base = imm & 0x3FF
        elif cmd == 4:
            self.itops = imm & 0x3FF
        elif cmd == 5:
            self.mode = imm & 3
        elif cmd in (0x14, 0x15, 0x17):
            self.vu.top = self.tops & 0x3FF
            self.vu.itop = self.itops
            self.alt_buffer = not self.alt_buffer
            self.tops = self.base + (self.offset if self.alt_buffer else 0)
            try:
                self.vu.run(frame, None if cmd == 0x17 else imm)
            except ValueError as e:
                raise ValueError(f"Frame {frame}, VIF command {cmd:#x}, VU PC {self.vu.pc:#x}: {e}") from e

    def payload(self, frame, cmd, count, imm, data):
        if self.through_frame is not None and frame > self.through_frame:
            return
        if cmd == 0x4A:
            self.vu.upload(imm & 0x7FF, data)
        elif cmd == 0x20:
            self.mask, = U32.unpack(data)
        elif cmd == 0x30:
            self.row = list(QW.unpack(data))
        elif cmd == 0x31:
            self.col = list(QW.unpack(data))
        else:
            self.unpack(cmd, count, imm, data)

    def unpack(self, cmd, count, imm, data):
        addr = (imm & 0x3FF) + (self.tops if imm & 0x8000 else 0)
        unsigned = bool(imm & 0x4000)
        ncomp = ((cmd >> 2) & 3) + 1
        elem = cmd & 3
        if elem == 3:
            if ncomp != 4:
                raise ValueError(f"Invalid UNPACK format {cmd:#x}")
            code = "H"
        else:
            code = ("I", "H", "B")[elem]
            if not unsigned and elem:
                code = code.lower()
        unit = struct.Struct("<" + code)
        pos = 0
        for index in range(count):
            cycle = index % self.wl
            if self.wl > self.cl and cycle >= self.cl:
                values = self.row[:]
                mode = 0
            elif elem == 3:
                bits, = unit.unpack_from(data, pos)
                pos += 2
                values = [(bits >> (5 * i) & 31) * 8 for i in range(3)] + [128 if bits >> 15 else 0]
                mode = 0
            else:
                values = []
                for lane in range(ncomp + (ncomp == 3)):
                    origin = pos + lane * unit.size
                    values.append(unit.unpack_from(data, origin)[0] if origin + unit.size <= len(data) else 0)
                pos += ncomp * unit.size
                if ncomp < 3:
                    values *= 4 // ncomp
                mode = self.mode
            row_index = min(cycle, 3)
            entry = self.vu.mem[addr & 0x3FF]
            for lane, value in enumerate(values):
                selector = (self.mask >> (8 * row_index + 2 * lane)) & 3 if cmd & 0x10 else 0
                if selector == 3:
                    continue
                if selector == 1:
                    value = self.row[lane]
                elif selector == 2:
                    value = self.col[row_index]
                else:
                    if mode in (1, 2):
                        value += self.row[lane]
                    if mode in (2, 3):
                        self.row[lane] = value & MASK32
                entry[lane] = value & MASK32
            addr += 1
            if self.wl <= self.cl and cycle == self.wl - 1:
                addr += self.cl - self.wl
