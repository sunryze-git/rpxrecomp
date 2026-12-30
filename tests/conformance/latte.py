"""R700 pixel shader assembler and the conformance suite and result file formats.

All words are stored little endian, which is how the Latte GPU reads shader code, textures and
render targets from memory. Both runners copy them to GPU memory unchanged.
"""

import struct
import zlib
from dataclasses import dataclass, field

SUITE_MAGIC = b"GX2S"
RESULT_MAGIC = b"GX2R"
FORMAT_VERSION = 1
# Texture suites: textures with mip levels and slices, and per-case texture and sampler bindings.
TEX_FORMAT_VERSION = 2

# GX2 surface formats.
FMT_RGBA32F = 0x823
FMT_RGBA32UI = 0x122

# ALU source selects.
SRC_0, SRC_1, SRC_1_INT, SRC_M1_INT, SRC_HALF, SRC_LIT, SRC_PV, SRC_PS = range(248, 256)

PRED_OFF, PRED_ZERO, PRED_ONE = 0, 2, 3
OMOD_OFF, OMOD_M2, OMOD_M4, OMOD_D2 = range(4)

# Opcodes the R700 runs only in the transcendental slot (Mesa r600_isa.h, r700 slots AF_S).
TRANS_ONLY_OP2 = {0x60, *range(0x61, 0x70), *range(0x73, 0x7A)}
TRANS_ONLY_OP3 = {0x0C}

SENTINEL = 0xCDCDCDCD
NO_BLOB = 0xFFFFFFFF


@dataclass
class Src:
    sel: int
    chan: int = 0
    neg: bool = False
    abs: bool = False
    rel: bool = False

    def __neg__(self):
        return Src(self.sel, self.chan, not self.neg, self.abs, self.rel)

    def absolute(self):
        return Src(self.sel, self.chan, self.neg, True, self.rel)


def gpr(index, chan):
    return Src(index, chan)


def rel(index, chan):
    """GPR index + AR.x."""
    return Src(index, chan, rel=True)


def const(sel):
    return Src(sel)


def lit(chan):
    return Src(SRC_LIT, chan)


PV = [Src(SRC_PV, c) for c in range(4)]
PS = Src(SRC_PS)


@dataclass
class Alu:
    op: int
    dst: int
    chan: int
    srcs: list
    op3: bool = False
    write: bool = True
    omod: int = OMOD_OFF
    clamp: bool = False
    pred_sel: int = PRED_OFF
    update_pred: bool = False
    update_exec: bool = False
    dst_rel: bool = False
    index_mode: int = 0
    trans: bool = False

    def trans_only(self):
        return self.trans or self.op in (TRANS_ONLY_OP3 if self.op3 else TRANS_ONLY_OP2)

    def encode(self, last):
        s = list(self.srcs) + [Src(SRC_0)] * (3 - len(self.srcs))
        w0 = (
            (s[0].sel & 0x1FF)
            | (int(s[0].rel) << 9)
            | ((s[0].chan & 3) << 10)
            | (int(s[0].neg) << 12)
            | ((s[1].sel & 0x1FF) << 13)
            | (int(s[1].rel) << 22)
            | ((s[1].chan & 3) << 23)
            | (int(s[1].neg) << 25)
            | ((self.index_mode & 7) << 26)
            | ((self.pred_sel & 3) << 29)
            | (int(last) << 31)
        )
        tail = ((self.dst & 0x7F) << 21) | (int(self.dst_rel) << 28) | ((self.chan & 3) << 29) | (int(self.clamp) << 31)
        if self.op3:
            if s[0].abs or s[1].abs or s[2].abs:
                raise ValueError("OP3 has no ABS modifier")
            w1 = (
                (s[2].sel & 0x1FF)
                | (int(s[2].rel) << 9)
                | ((s[2].chan & 3) << 10)
                | (int(s[2].neg) << 12)
                | ((self.op & 0x1F) << 13)
                | tail
            )
        else:
            w1 = (
                int(s[0].abs)
                | (int(s[1].abs) << 1)
                | (int(self.update_exec) << 2)
                | (int(self.update_pred) << 3)
                | (int(self.write) << 4)
                | ((self.omod & 3) << 5)
                | ((self.op & 0x7FF) << 7)
                | tail
            )
        return w0, w1


def op2(op, dst, chan, *srcs, **kw):
    return Alu(op, dst, chan, list(srcs), **kw)


def op3(op, dst, chan, *srcs, **kw):
    return Alu(op, dst, chan, list(srcs), op3=True, **kw)


@dataclass
class Group:
    insts: list
    literals: list = field(default_factory=list)

    def ordered(self):
        # Vector slots go first in x, y, z, w order, the transcendental slot last.
        vector = sorted((i for i in self.insts if not i.trans_only()), key=lambda i: i.chan)
        trans = [i for i in self.insts if i.trans_only()]
        if len({i.chan for i in vector}) != len(vector) or len(trans) > 1:
            raise ValueError("ALU group slot conflict")
        # A GPR read port serves one channel and reads one address per cycle. With the default bank
        # swizzles, vector source n is read in cycle n (VEC_012) and trans source n in cycle 2 - n
        # (SCL_210). The hardware does not reject a conflict; one read returns the other address.
        ports = {}
        for slot, inst in enumerate(vector + trans):
            for n, src in enumerate(inst.srcs):
                cycle = 2 - n if slot == len(vector) else n
                if src.sel < 128 and ports.setdefault((cycle, src.chan), (src.sel, src.rel)) != (src.sel, src.rel):
                    raise ValueError(f"GPR read port conflict in cycle {cycle}, channel {'xyzw'[src.chan]}")
        return vector + trans

    def words(self):
        insts = self.ordered()
        out = []
        for n, inst in enumerate(insts):
            out += inst.encode(n == len(insts) - 1)
        lits = [x & 0xFFFFFFFF for x in self.literals]
        used = [s.chan for i in insts for s in i.srcs if s.sel == SRC_LIT]
        if len(lits) > 4 or (used and max(used) >= len(lits)):
            raise ValueError("literal count does not match the literal selects")
        # Literals fill one slot (two words) or two slots.
        lits += [0] * ((-len(lits)) % 2)
        return out + lits


def group(*insts, literals=()):
    return Group(list(insts), list(literals))


BARRIER = 1 << 31


def cf_alu(addr, count):
    if not 1 <= count <= 128:
        raise ValueError("ALU clause holds 1 to 128 slots")
    return [addr, ((count - 1) << 18) | (8 << 26) | BARRIER]


def cf_tex(addr, count):
    return [addr, ((count - 1) << 10) | (1 << 23) | BARRIER]


def cf_export_done(gpr_index):
    sel = 0 | (1 << 3) | (2 << 6) | (3 << 9)
    return [(gpr_index << 15), sel | (1 << 21) | (0x28 << 23) | BARRIER]


def clauses(groups):
    """Splits groups into ALU clauses of at most 128 slots."""
    out, current, size = [], [], 0
    for g in groups:
        n = len(g.words()) // 2
        if size + n > 128:
            out.append(current)
            current, size = [], 0
        current.append(g)
        size += n
    if current:
        out.append(current)
    return out


def fixture_groups(width, height):
    # R0 holds the interpolated clip position, with row 0 at y = +1. Turn it into integer texel
    # coordinates in R1 with LOD 0 and clear R0. The console's SPI position input stayed empty.
    hw, hh = f32(width / 2), f32(height / 2)
    return [
        group(
            op3(0x10, 1, 0, gpr(0, 0), lit(0), lit(0)),
            op3(0x10, 1, 1, gpr(0, 1), lit(2), lit(1)),
            op2(0x19, 1, 2, const(SRC_0)),
            op2(0x19, 1, 3, const(SRC_0)),
            literals=[hw, hh, f32(-height / 2)],
        ),
        group(op2(0x14, 1, 0, gpr(1, 0)), op2(0x14, 1, 1, gpr(1, 1))),
        group(*(op2(0x19, 0, k, const(SRC_0)) for k in range(4)), op2(0x6B, 1, 0, gpr(1, 0))),
        group(op2(0x6B, 1, 1, gpr(1, 1))),
    ]


def f32(x):
    return struct.unpack("<I", struct.pack("<f", x))[0]


def pixel_program(body, textures, width, height):
    """Fixture clause, LD of each input texture into R2, R3, the body, then export R0."""
    alu = [fixture_groups(width, height)] + clauses(body)
    cf_slots = len(alu) + (1 if textures else 0) + 1
    addr = cf_slots + (cf_slots & 1)
    cf, code = [], []
    tex_after_first = bool(textures)
    for n, clause in enumerate(alu):
        words = [w for g in clause for w in g.words()]
        cf += cf_alu(addr + len(code) // 2, len(words) // 2)
        code += words
        if n == 0 and tex_after_first:
            cf += [0, 0]
    if textures:
        if len(code) % 4:
            code += [0, 0]
        tex_addr = addr + len(code) // 2
        cf[2:4] = cf_tex(tex_addr, textures)
        for t in range(textures):
            code += Tex(TEX_LD, 2 + t, 1, t, normalized=(0, 0, 0, 0)).words()
    cf += cf_export_done(0)
    cf += [0, 0] * (addr - cf_slots)
    return cf + code


@dataclass
class PixelRegs:
    num_gprs: int = 32
    stack: int = 1
    kill: bool = False

    def words(self):
        sq_pgm_resources_ps = self.num_gprs | (self.stack << 8) | (1 << 21)  # DX10_CLAMP, as GX2 sets it
        sq_pgm_exports_ps = 2
        spi_ps_in_control_0 = 1 | (1 << 28)  # one interpolant, PARAM0 in R0
        spi_ps_in_control_1 = 0
        num_input_cntl, input_cntl0 = 1, 0x8A
        cb_shader_mask, cb_shader_control = 0xF, 1
        db_shader_control = 0x10 | (0x40 if self.kill else 0)
        return [
            sq_pgm_resources_ps,
            sq_pgm_exports_ps,
            spi_ps_in_control_0,
            spi_ps_in_control_1,
            num_input_cntl,
            input_cntl0,
            cb_shader_mask,
            cb_shader_control,
            db_shader_control,
        ]


@dataclass
class Blob:
    width: int
    height: int
    words: list
    fmt: int = FMT_RGBA32UI


@dataclass
class Case:
    name: str
    body: list
    out_format: int
    blobs: tuple
    width: int = 64
    height: int = 64
    regs: PixelRegs = field(default_factory=PixelRegs)

    def program(self):
        return pixel_program(self.body, len(self.blobs), self.width, self.height)


def pack_name(name, size):
    raw = name.encode()
    if len(raw) >= size:
        raise ValueError(f"name too long: {name}")
    return raw + b"\0" * (size - len(raw))


def write_suite(path, suite_name, blobs, cases):
    out = bytearray()
    out += SUITE_MAGIC + struct.pack("<III", FORMAT_VERSION, len(blobs), len(cases))
    out += pack_name(suite_name, 32)
    for b in blobs:
        out += struct.pack("<IIII", b.fmt, b.width, b.height, len(b.words))
        out += struct.pack(f"<{len(b.words)}I", *b.words)
    for c in cases:
        words = c.program()
        idx = list(c.blobs) + [NO_BLOB] * (2 - len(c.blobs))
        out += pack_name(c.name, 48)
        out += struct.pack("<IIIII", c.width, c.height, c.out_format, *idx)
        out += struct.pack("<9I", *c.regs.words())
        out += struct.pack("<I", len(words)) + struct.pack(f"<{len(words)}I", *words)
    data = bytes(out)
    with open(path, "wb") as f:
        f.write(data)
    return zlib.crc32(data)


def read_suite(path):
    with open(path, "rb") as stream:
        data = stream.read()
    if data[:4] != SUITE_MAGIC:
        raise ValueError(f"{path}: not a suite file")
    version, nblobs, ncases = struct.unpack_from("<III", data, 4)
    if version == TEX_FORMAT_VERSION:
        return read_tex_suite(data)
    if version == VTX_FORMAT_VERSION:
        return read_vtx_suite(data)
    if version != FORMAT_VERSION:
        raise ValueError(f"{path}: suite version {version}")
    pos = 48
    blobs = []
    for _ in range(nblobs):
        fmt, w, h, n = struct.unpack_from("<IIII", data, pos)
        pos += 16
        blobs.append(Blob(w, h, list(struct.unpack_from(f"<{n}I", data, pos)), fmt))
        pos += 4 * n
    cases = []
    for _ in range(ncases):
        name = data[pos : pos + 48].split(b"\0")[0].decode()
        pos += 48
        w, h, fmt, b0, b1 = struct.unpack_from("<IIIII", data, pos)
        pos += 20 + 36
        (n,) = struct.unpack_from("<I", data, pos)
        pos += 4 + 4 * n
        cases.append(
            {"name": name, "width": w, "height": h, "out_format": fmt, "blobs": [b for b in (b0, b1) if b != NO_BLOB]}
        )
    return {"crc": zlib.crc32(data), "blobs": blobs, "cases": cases}


def read_results(path):
    with open(path, "rb") as stream:
        data = stream.read()
    if data[:4] != RESULT_MAGIC:
        raise ValueError(f"{path}: not a result file")
    version, ncases, crc = struct.unpack_from("<III", data, 4)
    if version != FORMAT_VERSION:
        raise ValueError(f"{path}: result version {version}")
    pos, cases = 16, []
    for _ in range(ncases):
        status, w, h = struct.unpack_from("<III", data, pos)
        pos += 12
        n = w * h * 4
        if pos + 4 * n > len(data):
            raise ValueError(f"{path}: truncated at case {len(cases)}")
        cases.append({"status": status, "width": w, "height": h, "words": struct.unpack_from(f"<{n}I", data, pos)})
        pos += 4 * n
    return {"crc": crc, "cases": cases}


# Texture suites (version 2).

DIM_1D, DIM_2D, DIM_3D, DIM_CUBE, DIM_1D_ARRAY, DIM_2D_ARRAY = range(6)
TILE_LINEAR_ALIGNED = 1
DEFAULT_COMP_MAP = 0x00010203


def offset_tile(mode, shift=0, swizzle=0):
    """Tile mode word of a texture without data. Each element holds its own byte offset >> shift in the tiled surface."""
    return mode | 0x100 | shift << 9 | swizzle << 16


# TEX instructions.
TEX_LD, TEX_GET_RESINFO, TEX_GET_NUM_SAMPLES, TEX_GET_LOD = 0x03, 0x04, 0x05, 0x06
TEX_GET_GRADIENTS_H, TEX_GET_GRADIENTS_V, TEX_SET_GRADIENTS_H, TEX_SET_GRADIENTS_V = 0x07, 0x08, 0x0B, 0x0C
TEX_GATHER4 = 0x0F
TEX_SAMPLE, TEX_SAMPLE_L, TEX_SAMPLE_LB, TEX_SAMPLE_LZ, TEX_SAMPLE_G = 0x10, 0x11, 0x12, 0x13, 0x14
TEX_SAMPLE_G_L, TEX_SAMPLE_G_LB, TEX_SAMPLE_G_LZ = 0x15, 0x16, 0x17
TEX_SAMPLE_C, TEX_SAMPLE_C_L, TEX_SAMPLE_C_LB, TEX_SAMPLE_C_LZ = 0x18, 0x19, 0x1A, 0x1B
TEX_SAMPLE_C_G, TEX_SAMPLE_C_G_L, TEX_SAMPLE_C_G_LB, TEX_SAMPLE_C_G_LZ = 0x1C, 0x1D, 0x1E, 0x1F

SEL_X, SEL_Y, SEL_Z, SEL_W, SEL_0, SEL_1, SEL_MASK = 0, 1, 2, 3, 4, 5, 7


def format_bits(fmt):
    """Bits per element (pixel, or 4x4 block for BC formats), as runtime/gx2_surface.cpp."""
    base = fmt & 0x3F
    if base in (0x01, 0x02, 0x03):
        return 8
    if 0x05 <= base <= 0x0C:
        return 16
    if base in (0x1C, 0x1D, 0x1E, 0x1F, 0x20, 0x31, 0x34):
        return 64
    if base in (0x22, 0x23, 0x32, 0x33, 0x35):
        return 128
    return 32


_CHANNELS = {
    0x01: 1,
    0x02: 2,
    0x05: 1,
    0x06: 1,
    0x07: 2,
    0x08: 3,
    0x0A: 4,
    0x0B: 4,
    0x0C: 4,
    0x0D: 1,
    0x0E: 1,
    0x0F: 2,
    0x10: 2,
    0x11: 2,
    0x16: 3,
    0x19: 4,
    0x1A: 4,
    0x1B: 4,
    0x1C: 2,
    0x1D: 2,
    0x1E: 2,
    0x1F: 4,
    0x20: 4,
    0x22: 4,
    0x23: 4,
    0x31: 4,
    0x32: 4,
    0x33: 4,
    0x34: 1,
    0x35: 2,
}


def format_channels(fmt):
    """Channels the format stores, or 4 when unknown."""
    return _CHANNELS.get(fmt & 0x3F, 4)


def is_block_compressed(fmt):
    return 0x31 <= (fmt & 0x3F) <= 0x35


def level_extent(dim, width, height, depth, level, fmt):
    """Elements per row, rows and slices of one mip level."""
    w = max(1, width >> level)
    h = 1 if dim in (DIM_1D, DIM_1D_ARRAY) else max(1, height >> level)
    slices = max(1, depth >> level) if dim == DIM_3D else depth
    if is_block_compressed(fmt):
        w, h = (w + 3) // 4, (h + 3) // 4
    return w, h, slices


@dataclass
class Texture:
    """A linear texture. data holds every level, each slice of it and each row, tightly packed."""

    dim: int
    fmt: int
    width: int
    height: int
    depth: int
    mips: int
    data: bytes
    tile_mode: int = TILE_LINEAR_ALIGNED

    def expected_size(self):
        size = 0
        if self.tile_mode & 0x100:
            return 0
        for level in range(self.mips):
            w, h, s = level_extent(self.dim, self.width, self.height, self.depth, level, self.fmt)
            size += w * h * s * format_bits(self.fmt) // 8
        return size


@dataclass
class Tex:
    op: int
    dst: int
    src: int
    resource: int
    sampler: int = 0
    dst_sel: tuple = (0, 1, 2, 3)
    src_sel: tuple = (0, 1, 2, 3)
    normalized: tuple = (True, True, True, True)
    lod_bias: int = 0
    offset: tuple = (0, 0, 0)
    whole_quad: bool = False
    frac_mode: bool = False

    def words(self):
        nx, ny, nz, nw = (int(bool(n)) for n in self.normalized)
        w0 = (
            (self.op & 0x1F)
            | (int(self.frac_mode) << 5)
            | (int(self.whole_quad) << 7)
            | ((self.resource & 0xFF) << 8)
            | ((self.src & 0x7F) << 16)
        )
        d = self.dst_sel
        w1 = (
            (self.dst & 0x7F)
            | (d[0] << 9)
            | (d[1] << 12)
            | (d[2] << 15)
            | (d[3] << 18)
            | ((self.lod_bias & 0x7F) << 21)
            | (nx << 28)
            | (ny << 29)
            | (nz << 30)
            | (nw << 31)
        )
        o, s = self.offset, self.src_sel
        w2 = (
            (o[0] & 31)
            | ((o[1] & 31) << 5)
            | ((o[2] & 31) << 10)
            | ((self.sampler & 31) << 15)
            | (s[0] << 20)
            | (s[1] << 23)
            | (s[2] << 26)
            | (s[3] << 29)
        )
        return [w0, w1 & 0xFFFFFFFF, w2 & 0xFFFFFFFF, 0]


def program(parts):
    """CF program for ("alu", [Group]) and ("tex", [Tex]) clauses, then the export of R0."""
    expanded = []
    for kind, items in parts:
        if kind == "alu":
            expanded += [("alu", c) for c in clauses(items)]
        else:
            expanded += [("tex", items[i : i + 8]) for i in range(0, len(items), 8)]
    cf_slots = len(expanded) + 1
    addr = cf_slots + (cf_slots & 1)
    cf, code = [], []
    for kind, items in expanded:
        if kind == "alu":
            words = [w for g in items for w in g.words()]
            cf += cf_alu(addr + len(code) // 2, len(words) // 2)
            code += words
        else:
            # TEX clauses start on a 16-byte boundary.
            if len(code) % 4:
                code += [0, 0]
            cf += cf_tex(addr + len(code) // 2, len(items))
            for t in items:
                code += t.words()
    cf += cf_export_done(0)
    cf += [0, 0] * (addr - cf_slots)
    return cf + code


def tex_fixture(width, height, inputs):
    """Integer pixel coordinates in R1, then the coordinate textures on units 0 and 1 in R2 and R3."""
    out = [("alu", fixture_groups(width, height))]
    if inputs:
        out.append(("tex", [Tex(TEX_LD, 2 + t, 1, t, normalized=(0, 0, 0, 0)) for t in range(inputs)]))
    return out


@dataclass
class Binding:
    unit: int
    texture: int
    fmt: int = 0  # 0 keeps the texture's format
    first_mip: int = 0
    num_mips: int = 0  # 0 means every level from first_mip
    first_slice: int = 0
    num_slices: int = 0  # 0 means every slice from first_slice
    comp_map: int = DEFAULT_COMP_MAP

    def words(self):
        return [
            self.unit,
            self.texture,
            self.fmt,
            self.first_mip,
            self.num_mips,
            self.first_slice,
            self.num_slices,
            self.comp_map,
        ]


CLAMP_WRAP, CLAMP_MIRROR, CLAMP_LAST, CLAMP_MIRROR_ONCE = range(4)
CLAMP_HALF_BORDER, CLAMP_MIRROR_ONCE_HALF_BORDER, CLAMP_BORDER, CLAMP_MIRROR_ONCE_BORDER = range(4, 8)


def sampler_words(
    clamp=(CLAMP_LAST,) * 3,
    mag=0,
    min=0,
    z=0,
    mip=0,
    aniso=0,
    border=0,
    compare=0,
    min_lod=0,
    max_lod=0x3FF,
    bias=0,
    w0=0,
    w2=0x80000000,
):
    """SQ_TEX_SAMPLER_WORD0-2. LODs and bias are raw fixed point in 64ths; w0 and w2 add other bits."""
    word0 = (
        clamp[0]
        | (clamp[1] << 3)
        | (clamp[2] << 6)
        | (mag << 9)
        | (min << 12)
        | (z << 15)
        | (mip << 17)
        | (aniso << 19)
        | (border << 22)
        | (compare << 26)
        | w0
    )
    word1 = (min_lod & 0x3FF) | ((max_lod & 0x3FF) << 10) | ((bias & 0xFFF) << 20)
    return [word0 & 0xFFFFFFFF, word1, w2 & 0xFFFFFFFF]


@dataclass
class Sampler:
    unit: int
    regs: list = field(default_factory=sampler_words)
    border: tuple = (0, 0, 0, 0)  # float bits, for border type 3

    def words(self):
        return [self.unit, *self.regs, *self.border]


@dataclass
class TexCase:
    name: str
    clauses: list
    bindings: list
    samplers: list = field(default_factory=list)
    width: int = 64
    height: int = 64
    out_format: int = FMT_RGBA32UI
    regs: PixelRegs = field(default_factory=PixelRegs)


def write_tex_suite(path, suite_name, textures, cases):
    out = bytearray()
    out += SUITE_MAGIC + struct.pack("<III", TEX_FORMAT_VERSION, len(textures), len(cases))
    out += pack_name(suite_name, 32)
    for t in textures:
        if len(t.data) != t.expected_size():
            raise ValueError(f"texture {t.fmt:#x} {t.width}x{t.height}x{t.depth}: {len(t.data)} bytes")
        data = t.data + b"\0" * (-len(t.data) % 4)
        out += struct.pack("<8I", t.dim, t.fmt, t.width, t.height, t.depth, t.mips, t.tile_mode, len(t.data))
        out += data
    for c in cases:
        words = program(c.clauses)
        out += pack_name(c.name, 48)
        out += struct.pack("<5I", c.width, c.height, c.out_format, len(c.bindings), len(c.samplers))
        out += struct.pack("<9I", *c.regs.words())
        for b in c.bindings:
            if b.texture >= len(textures):
                raise ValueError(f"{c.name}: texture {b.texture}")
            out += struct.pack("<8I", *b.words())
        for s in c.samplers:
            out += struct.pack("<8I", *s.words())
        out += struct.pack("<I", len(words)) + struct.pack(f"<{len(words)}I", *words)
    data = bytes(out)
    with open(path, "wb") as f:
        f.write(data)
    return zlib.crc32(data)


def read_tex_suite(data):
    version, ntex, ncases = struct.unpack_from("<III", data, 4)
    pos, textures = 48, []
    for _ in range(ntex):
        dim, fmt, w, h, d, mips, tile, size = struct.unpack_from("<8I", data, pos)
        pos += 32
        textures.append(Texture(dim, fmt, w, h, d, mips, data[pos : pos + size], tile))
        pos += size + (-size % 4)
    cases = []
    for _ in range(ncases):
        name = data[pos : pos + 48].split(b"\0")[0].decode()
        pos += 48
        w, h, fmt, nbind, nsamp = struct.unpack_from("<5I", data, pos)
        pos += 20 + 36
        bindings = [Binding(*struct.unpack_from("<8I", data, pos + 32 * i)) for i in range(nbind)]
        pos += 32 * nbind
        samplers = []
        for i in range(nsamp):
            v = struct.unpack_from("<8I", data, pos + 32 * i)
            samplers.append(Sampler(v[0], list(v[1:4]), tuple(v[4:8])))
        pos += 32 * nsamp
        (n,) = struct.unpack_from("<I", data, pos)
        pos += 4 + 4 * n
        cases.append(
            {"name": name, "width": w, "height": h, "out_format": fmt, "bindings": bindings, "samplers": samplers}
        )
    return {"crc": zlib.crc32(data), "version": version, "textures": textures, "cases": cases}


# Vertex fetch, vertex shader and stream-out suites (version 3).

VTX_FORMAT_VERSION = 3

# CF instructions of vertex and fetch shaders.
CF_VTX, CF_VTX_TC, CF_CALL_FS, CF_RETURN = 0x02, 0x03, 0x13, 0x14
CF_MEM_STREAM0, CF_MEM_RING, CF_EXPORT, CF_EXPORT_DONE = 0x20, 0x26, 0x27, 0x28
EXPORT_PIXEL, EXPORT_POS, EXPORT_PARAM = 0, 1, 2
VTX_FETCH, VTX_SEMANTIC = 0, 1
FETCH_VERTEX, FETCH_INSTANCE, FETCH_NO_INDEX_OFFSET = 0, 1, 2
NUM_NORM, NUM_INT, NUM_SCALED = 0, 1, 2
SWAP_NONE, SWAP_8IN16, SWAP_8IN32, SWAP_8IN64 = 0, 1, 2, 3
VERTEX_BUFFER_ID = 160  # VTX BUFFER_ID of vertex buffer 0

# Ops of a version 3 case, applied in order inside the case's display list. Argument counts follow.
OP_ATTRIB = 1  # index, slot, offset, size, stride: GX2SetAttribBuffer
OP_DRAW = 2  # mode, count, first vertex, instances, first instance: GX2DrawEx or GX2DrawEx2
OP_DRAW_INDEXED = 3  # mode, count, index type, slot, offset, base vertex, instances, first instance
OP_DRAW_IMMEDIATE = 4  # mode, count, index type, slot, offset, instances: GX2DrawIndexedImmediateEx
OP_RESTART = 5  # index: GX2SetPrimitiveRestartIndex
OP_SO_BUFFER = 6  # index, slot, offset, size, stride, context slot, context offset: GX2SetStreamOutBuffer
OP_SO_CONTEXT = 7  # index, reset: GX2SetStreamOutContext
OP_SO_SAVE = 8  # index: GX2SaveStreamOutContext
OP_SO_ENABLE = 9  # enable: GX2SetStreamOutEnable
OP_SO_DRAW = 10  # mode, slot, context slot, stride: GX2DrawStreamOut of that buffer and context
OP_QUERY_BEGIN = 11  # type, slot, offset: GX2QueryBegin
OP_QUERY_END = 12  # type, slot, offset: GX2QueryEnd
OP_CLIP = 13  # rasterize, zclip: GX2SetRasterizerClipControl
OP_RESOURCE = 14  # resource, slot, offset, words 1 to 6: SET_RESOURCE with word 0 the slot's GPU address
OP_CONTEXT_REG = 15  # register address, value: SET_CONTEXT_REG
OP_POINT_SIZE = 16  # width, height (float bits): GX2SetPointSize
OP_POINT_LIMITS = 17  # min, max (float bits): GX2SetPointLimits
OP_INVALIDATE = 18  # mode, slot: GX2Invalidate of the whole slot
OP_SYNC = 19  # ends the display list here, runs it and waits for GX2DrawDone
OP_DEPTH = 20  # depth slot, GX2 surface format
OP_TARGET = 21  # first op only, GX2 color format and tile mode
OP_MSAA = 22  # color slot, auxiliary slot, log2(samples)
OP_RESOLVE = 23  # resolve the multisample buffer to the regular target
OP_GEOMETRY = 24  # ES, GS, copy, two ring slots, ES/vertex strides, max vertices, output primitive
OP_ARGS = {
    OP_ATTRIB: 5,
    OP_DRAW: 5,
    OP_DRAW_INDEXED: 8,
    OP_DRAW_IMMEDIATE: 6,
    OP_RESTART: 1,
    OP_SO_BUFFER: 7,
    OP_SO_CONTEXT: 2,
    OP_SO_SAVE: 1,
    OP_SO_ENABLE: 1,
    OP_SO_DRAW: 4,
    OP_QUERY_BEGIN: 3,
    OP_QUERY_END: 3,
    OP_CLIP: 2,
    OP_RESOURCE: 9,
    OP_CONTEXT_REG: 2,
    OP_POINT_SIZE: 2,
    OP_POINT_LIMITS: 2,
    OP_INVALIDATE: 2,
    OP_SYNC: 0,
    OP_DEPTH: 2,
    OP_TARGET: 2,
    OP_MSAA: 3,
    OP_RESOLVE: 0,
    OP_GEOMETRY: 9,
}
QUERY_STREAMOUT_STATS = 3  # GX2_QUERY_TYPE_STREAMOUT_STATS_GPU
PRIM_POINTS, PRIM_LINES, PRIM_LINE_STRIP, PRIM_TRIANGLES, PRIM_TRIANGLE_FAN, PRIM_TRIANGLE_STRIP = 1, 2, 3, 4, 5, 6
PRIM_RECTS, PRIM_LINE_LOOP, PRIM_QUADS, PRIM_QUAD_STRIP = 17, 18, 19, 20
INDEX_U16_LE, INDEX_U32_LE, INDEX_U16, INDEX_U32 = 0, 1, 4, 9


@dataclass
class Vtx:
    """One VTX instruction. dst is the semantic ID for SEMANTIC, the GPR for FETCH."""

    dst: int
    fmt: int
    buffer: int = VERTEX_BUFFER_ID
    num: int = NUM_NORM
    signed: bool = False
    srf: bool = False
    sel: tuple = (0, 1, 2, 3)
    offset: int = 0
    endian: int = SWAP_NONE
    inst: int = VTX_SEMANTIC
    fetch_type: int = FETCH_VERTEX
    src_gpr: int = 0
    src_sel: int = 0
    mega_count: int = 0
    mega_fetch: bool = True
    use_const: bool = False
    no_stride: bool = False
    dst_rel: bool = False

    def words(self):
        w0 = (
            (self.inst & 31)
            | ((self.fetch_type & 3) << 5)
            | ((self.buffer & 0xFF) << 8)
            | ((self.src_gpr & 0x7F) << 16)
            | ((self.src_sel & 3) << 24)
            | ((self.mega_count & 63) << 26)
        )
        s = self.sel
        w1 = (
            (self.dst & 0xFF)
            | (int(self.dst_rel) << 7)
            | (s[0] << 9)
            | (s[1] << 12)
            | (s[2] << 15)
            | (s[3] << 18)
            | (int(self.use_const) << 21)
            | ((self.fmt & 63) << 22)
            | ((self.num & 3) << 28)
            | (int(self.signed) << 30)
            | (int(self.srf) << 31)
        )
        w2 = (
            (self.offset & 0xFFFF)
            | ((self.endian & 3) << 16)
            | (int(self.no_stride) << 18)
            | (int(self.mega_fetch) << 19)
        )
        return [w0 & 0xFFFFFFFF, w1 & 0xFFFFFFFF, w2, 0]


def cf_vtx(addr, count, inst=CF_VTX, barrier=True):
    if not 1 <= count <= 16:
        raise ValueError("VTX clause holds 1 to 16 fetches")
    n = count - 1
    return [addr, ((n & 7) << 10) | ((n >> 3) << 19) | (inst << 23) | (BARRIER if barrier else 0)]


def fetch_program(fetches):
    """Fetch shader as GX2InitFetchShaderEx lays it out: VTX_TC clauses of up to 16 fetches without
    BARRIER, then RETURN."""
    chunks = [fetches[i : i + 16] for i in range(0, len(fetches), 16)] or [[]]
    cf_slots = len(chunks) + 1
    addr = cf_slots + (cf_slots & 1)
    cf, code = [], []
    for chunk in chunks:
        if chunk:
            cf += cf_vtx(addr + len(code) // 2, len(chunk), CF_VTX_TC, False)
            for f in chunk:
                code += f.words()
    cf += [0, (CF_RETURN << 23) | BARRIER]
    cf += [0, 0] * (addr - len(cf) // 2)
    return cf + code


@dataclass
class Export:
    """CF_ALLOC_EXPORT. A memory export uses ("stream", n) or ("ring", 0)."""

    kind: object
    gpr: int
    base: int = 0
    sel: tuple = (0, 1, 2, 3)  # POS and PARAM swizzle
    mask: int = 0xF  # stream component mask
    elem_size: int = 3
    array_size: int = 0xFFF
    burst: int = 1
    mem_type: int = 0  # WRITE

    def words(self, done, end):
        if isinstance(self.kind, tuple):
            w0 = (
                (self.base & 0x1FFF)
                | ((self.mem_type & 3) << 13)
                | ((self.gpr & 0x7F) << 15)
                | ((self.elem_size & 3) << 30)
            )
            w1 = (
                (self.array_size & 0xFFF)
                | ((self.mask & 15) << 12)
                | (((self.burst - 1) & 15) << 17)
                | ((CF_MEM_RING if self.kind[0] == "ring" else CF_MEM_STREAM0 + self.kind[1]) << 23)
            )
        else:
            w0 = (
                (self.base & 0x1FFF)
                | ((self.kind & 3) << 13)
                | ((self.gpr & 0x7F) << 15)
                | ((self.elem_size & 3) << 30)
            )
            s = self.sel
            w1 = (
                s[0]
                | (s[1] << 3)
                | (s[2] << 6)
                | (s[3] << 9)
                | (((self.burst - 1) & 15) << 17)
                | ((CF_EXPORT_DONE if done else CF_EXPORT) << 23)
            )
        return [w0 & 0xFFFFFFFF, (w1 | (int(end) << 21) | BARRIER) & 0xFFFFFFFF]


def vertex_program(parts):
    """VS from ("call_fs",), ("alu", [Group]), ("vtx", [Vtx]) and ("export", Export) parts, in order.
    The last POS and PARAM exports become EXPORT_DONE and the last part ends the program."""
    expanded = []
    for part in parts:
        if part[0] == "alu":
            expanded += [("alu", c) for c in clauses(part[1])]
        elif part[0] == "vtx":
            expanded += [("vtx", part[1][i : i + 16]) for i in range(0, len(part[1]), 16)]
        else:
            expanded.append(part)
    exports = [i for i, p in enumerate(expanded) if p[0] == "export"]
    if not exports or exports[-1] != len(expanded) - 1:
        raise ValueError("a vertex shader ends with an export")
    last_of = {}
    for i in exports:
        if not isinstance(expanded[i][1].kind, tuple):
            last_of[expanded[i][1].kind] = i
    addr = len(expanded) + (len(expanded) & 1)
    cf, code = [], []
    for i, part in enumerate(expanded):
        if part[0] == "call_fs":
            cf += [0, (CF_CALL_FS << 23) | BARRIER]
        elif part[0] == "alu":
            words = [w for g in part[1] for w in g.words()]
            cf += cf_alu(addr + len(code) // 2, len(words) // 2)
            code += words
        elif part[0] == "vtx":
            if len(code) % 4:
                code += [0, 0]
            cf += cf_vtx(addr + len(code) // 2, len(part[1]))
            for f in part[1]:
                code += f.words()
        else:
            cf += part[1].words(i in last_of.values(), i == len(expanded) - 1)
    cf += [0, 0] * (addr - len(cf) // 2)
    return cf + code


@dataclass
class VertexRegs:
    """GX2VertexShader regs, in its field order."""

    num_gprs: int = 16
    stack: int = 1
    primitive_id: int = 0
    param_exports: int = 1
    out_ids: list = field(default_factory=lambda: [0xFFFFFF00])
    vs_out_cntl: int = 0
    semantics: list = field(default_factory=list)  # semantic ID that GPR i + 1 receives
    strmout_buffer_en: int = 0
    reuse_block: int = 0xE
    reuse_depth: int = 0x10
    strides: tuple = (0, 0, 0, 0)  # GX2VertexShader streamOutStride, bytes

    def words(self):
        ids = list(self.out_ids) + [0xFFFFFFFF] * (10 - len(self.out_ids))
        sem = list(self.semantics) + [0xFF] * (32 - len(self.semantics))
        out = [
            self.num_gprs | (self.stack << 8),
            self.primitive_id,
            max(self.param_exports - 1, 0) << 1,
            len(self.out_ids),
            *ids,
            self.vs_out_cntl,
            0xFFFFFFFF,
            len(self.semantics),
            *sem,
            self.strmout_buffer_en,
            self.reuse_block,
            self.reuse_depth,
        ]
        assert len(out) == 52
        return out + [int(any(self.strides)), *self.strides]


@dataclass
class PixelRegs41:
    """GX2PixelShader regs, in its field order: one flat interpolant per entry of inputs."""

    num_gprs: int = 8
    stack: int = 1
    inputs: list = field(default_factory=lambda: [0])  # semantic ID per interpolant
    flat: bool = True
    position: bool = False  # SPI_PS_IN_CONTROL_0 POSITION_ENA, into the GPR after the interpolants

    def words(self):
        n = len(self.inputs)
        cntl = [(s & 0xFF) | ((1 << 10) if self.flat else 0) for s in self.inputs] + [0] * (32 - n)
        # Position consumes an interpolation slot but has no semantic entry.
        count = n + int(self.position)
        if count > 32:
            raise ValueError("too many pixel shader inputs")
        control0 = count | ((1 << 8) | (n << 10) if self.position else 0) | (1 << 28)
        out = [self.num_gprs | (self.stack << 8) | (1 << 21), 2, control0, 0, n, *cntl, 0xF, 1, 0x10, 0]
        assert len(out) == 41
        return out


@dataclass
class Slot:
    """A memory range of a case. Bytes from the blob, the rest filled with the fill word."""

    size: int
    blob: int = NO_BLOB
    fill: int = SENTINEL


@dataclass
class FetchStream:
    """GX2AttribStream."""

    location: int
    buffer: int
    offset: int
    format: int
    per_instance: int = 0
    divisor: int = 0
    mask: int = 0x00010203
    endian: int = 3  # GX2_ENDIAN_SWAP_DEFAULT

    def words(self):
        return [
            self.location,
            self.buffer,
            self.offset,
            self.format,
            self.per_instance,
            self.divisor,
            self.mask,
            self.endian,
        ]


@dataclass
class VtxCase:
    name: str
    fetch: list  # Vtx
    vs: list  # vertex_program parts
    vs_regs: VertexRegs
    ops: list  # (op, *args)
    slots: list  # Slot
    readbacks: list  # (slot, offset, bytes)
    streams: list = field(default_factory=list)  # FetchStream, when GX2InitFetchShaderEx makes the console's shader
    divisors: tuple = ()
    ps: list = None  # pixel program words; None draws without a target
    ps_regs: PixelRegs41 = field(default_factory=PixelRegs41)
    width: int = 0
    height: int = 0


def gx2_fetch_divisors(streams):
    divs = []
    for s in streams:
        if s.per_instance and s.divisor > 1 and s.divisor not in divs:
            divs.append(s.divisor)
    return tuple(divs)


def write_vtx_suite(path, suite_name, blobs, cases):
    out = bytearray()
    out += SUITE_MAGIC + struct.pack("<III", VTX_FORMAT_VERSION, len(blobs), len(cases))
    out += pack_name(suite_name, 32)
    for b in blobs:
        out += struct.pack("<I", len(b)) + b + b"\0" * (-len(b) % 4)
    for c in cases:
        fs = fetch_program(c.fetch)
        vs = vertex_program(c.vs)
        ps = c.ps or []
        ops = []
        for op in c.ops:
            if len(op) - 1 != OP_ARGS[op[0]]:
                raise ValueError(f"{c.name}: op {op[0]} takes {OP_ARGS[op[0]]} arguments")
            ops += [x & 0xFFFFFFFF for x in op]
        for s in c.slots:
            if s.blob != NO_BLOB and len(blobs[s.blob]) > s.size:
                raise ValueError(f"{c.name}: blob {s.blob} does not fit its slot")
        out += pack_name(c.name, 48)
        out += struct.pack("<IIII", c.width, c.height, len(c.slots), len(c.readbacks))
        for s in c.slots:
            out += struct.pack("<III", s.size, s.blob, s.fill)
        for r in c.readbacks:
            out += struct.pack("<III", *r)
        divs = list(c.divisors) + [0] * (2 - len(c.divisors))
        out += struct.pack("<5I", len(c.divisors), *divs, len(c.streams), len(fs))
        for s in c.streams:
            out += struct.pack("<8I", *s.words())
        out += struct.pack(f"<{len(fs)}I", *fs)
        out += struct.pack("<57I", *c.vs_regs.words()) + struct.pack("<I", len(vs)) + struct.pack(f"<{len(vs)}I", *vs)
        out += struct.pack("<41I", *c.ps_regs.words()) + struct.pack("<I", len(ps)) + struct.pack(f"<{len(ps)}I", *ps)
        out += struct.pack("<I", len(ops)) + struct.pack(f"<{len(ops)}I", *ops)
    data = bytes(out)
    with open(path, "wb") as f:
        f.write(data)
    return zlib.crc32(data)


def read_vtx_suite(data):
    _, nblobs, ncases = struct.unpack_from("<III", data, 4)
    pos, blobs = 48, []
    for _ in range(nblobs):
        (n,) = struct.unpack_from("<I", data, pos)
        blobs.append(data[pos + 4 : pos + 4 + n])
        pos += 4 + n + (-n % 4)
    cases = []
    for _ in range(ncases):
        name = data[pos : pos + 48].split(b"\0")[0].decode()
        pos += 48
        w, h, nslots, nread = struct.unpack_from("<4I", data, pos)
        pos += 16
        slots = [Slot(*struct.unpack_from("<III", data, pos + 12 * i)) for i in range(nslots)]
        pos += 12 * nslots
        reads = [struct.unpack_from("<III", data, pos + 12 * i) for i in range(nread)]
        pos += 12 * nread
        ndiv, d0, d1, nstreams, nfs = struct.unpack_from("<5I", data, pos)
        pos += 20
        streams = [FetchStream(*struct.unpack_from("<8I", data, pos + 32 * i)) for i in range(nstreams)]
        pos += 32 * nstreams
        fs = list(struct.unpack_from(f"<{nfs}I", data, pos))
        pos += 4 * nfs
        vs_regs = struct.unpack_from("<57I", data, pos)
        pos += 4 * 57
        (nvs,) = struct.unpack_from("<I", data, pos)
        vs = list(struct.unpack_from(f"<{nvs}I", data, pos + 4))
        pos += 4 + 4 * nvs + 4 * 41
        (nps,) = struct.unpack_from("<I", data, pos)
        pos += 4 + 4 * nps
        (nops,) = struct.unpack_from("<I", data, pos)
        ops = list(struct.unpack_from(f"<{nops}I", data, pos + 4))
        pos += 4 + 4 * nops
        cases.append(
            {
                "name": name,
                "width": w,
                "height": h,
                "slots": slots,
                "readbacks": reads,
                "divisors": [d0, d1][:ndiv],
                "streams": streams,
                "fetch": fs,
                "vs_regs": vs_regs,
                "vs": vs,
                "ops": ops,
            }
        )
    return {"crc": zlib.crc32(data), "version": VTX_FORMAT_VERSION, "blobs": blobs, "cases": cases}


def read_vtx_results(path):
    """The context registers 0x28000 to 0x28FFC at suite start, then per case: status, target
    words, readback bytes, the console's GX2 fetch shader words, the case's command words, the
    word count of each display list they came in, and the GPU address of each slot followed by the
    fetch, vertex and pixel programs and the target."""
    data = open(path, "rb").read()
    if data[:4] != RESULT_MAGIC:
        raise ValueError(f"{path}: not a result file")
    version, ncases, crc = struct.unpack_from("<III", data, 4)
    if version != VTX_FORMAT_VERSION:
        raise ValueError(f"{path}: result version {version}")
    pos, cases = 16, []

    def words():
        nonlocal pos
        (n,) = struct.unpack_from("<I", data, pos)
        if pos + 4 + 4 * n > len(data):
            raise ValueError(f"{path}: truncated at case {len(cases)}")
        out = list(struct.unpack_from(f"<{n}I", data, pos + 4))
        pos += 4 + 4 * n
        return out

    context = words()
    for _ in range(ncases):
        if pos + 12 > len(data):
            raise ValueError(f"{path}: truncated at case {len(cases)}")
        status, w, h = struct.unpack_from("<III", data, pos)
        pos += 12
        target = list(struct.unpack_from(f"<{w * h * 4}I", data, pos))
        pos += 16 * w * h
        (n,) = struct.unpack_from("<I", data, pos)
        readback = data[pos + 4 : pos + 4 + n]
        pos += 4 + n + (-n % 4)
        cases.append(
            {
                "status": status,
                "width": w,
                "height": h,
                "target": target,
                "readback": readback,
                "fetch": words(),
                "commands": words(),
                "segments": words(),
                "addresses": words(),
            }
        )
    return {"crc": crc, "context": context, "cases": cases}
