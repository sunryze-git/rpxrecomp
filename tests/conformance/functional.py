"""GX2 functional equivalence v2. Unknown outputs stay strict."""

import csv
from collections import defaultdict
from struct import iter_unpack, pack, unpack, unpack_from

from gen_tex import FORMATS
from latte import is_block_compressed
from stability import observable

HARDWARE_DRIVERS = ("radv", "anv", "turnip")
PASS = {"Exact match", "Equivalent"}


# Vulkan's SPIR-V environment, "Precision and Operation of SPIR-V Instructions"
# and "Precision of GLSL.std.450 Instructions", bounds operations against the
# mathematical result. These are comparison budgets for two rounded outputs,
# not Vulkan guarantees for an entire translated shader.
BASIC_ULP = 2
SPECIAL_ULP = 8
SPECIAL_ABS = 2 ** -20
BASIC = set("""
    ADD MUL MUL_IEEE MULADD MULADD_M2 MULADD_M4 MULADD_D2 MULADD_IEEE
    MULADD_IEEE_M2 MULADD_IEEE_M4 MULADD_IEEE_D2 DOT4 DOT4_IEEE INT_TO_FLT UINT_TO_FLT
    MAX MIN MAX_DX10 MIN_DX10 MAX4 FRACT TRUNC CEIL RNDNE FLOOR PVPS
""".split())
SPECIAL = set("""
    SIN COS EXP_IEEE LOG_CLAMPED LOG_IEEE RECIP_CLAMPED RECIP_FF RECIP_IEEE
    RECIPSQRT_CLAMPED RECIPSQRT_FF RECIPSQRT_IEEE SQRT_IEEE CUBE
    MUL_LIT MUL_LIT_M2 MUL_LIT_M4 MUL_LIT_D2
""".split())


def float_equal(x, y, ulp=0, absolute=0, signed_zero=False):
    if x == y:
        return True
    a, b = x & 0x7FFFFFFF, y & 0x7FFFFFFF
    if max(a, b) >= 0x7F800000:
        return min(a, b) > 0x7F800000  # Both NaNs. Equal infinities matched above.
    if not min(a, b) and max(a, b) < 0x00800000:
        return not signed_zero or (x ^ y) < 0x80000000
    if a and b and (x ^ y) >= 0x80000000:
        return False
    if abs(a - b) <= ulp:
        return True
    if not absolute:
        return False
    left, right = unpack("<2f", pack("<2I", x, y))
    return abs(left - right) <= absolute


def alu_equal(case, meta, ref, got):
    op = case["name"].partition(" ")[0]
    if op not in BASIC | SPECIAL | {"MOV", "IDENTITY"}:
        return False
    # The gap generator stores float results in a raw integer target and
    # fills the other lanes with sentinels or literal zeroes.
    lanes = 4
    if meta.get("kind") == "gap":
        if op == "MAX4":
            lanes = 1
        elif op.startswith(("MUL_LIT", "MULADD_IEEE")):
            lanes = 2
        else:
            return False
    elif meta.get("int_result") is not False:
        return False
    if op == "CUBE":
        lanes = 3  # The face index is discrete.
    preserve = op in ("MOV", "IDENTITY")
    ulp = SPECIAL_ULP if op in SPECIAL else 0 if preserve else BASIC_ULP
    absolute = SPECIAL_ABS if op in SPECIAL else 0
    return all(x == y or (i % 4 < lanes and float_equal(x, y, ulp, absolute, preserve))
               for i, (x, y) in enumerate(zip(ref, got, strict=True)))


def texture_equal(suite, case, meta, ref, got):
    if meta.get("result") != "float":
        return False
    op = meta.get("op", "")
    binding = next((b for b in case["bindings"] if b.unit == 2), None)
    sampler = next((s for s in case["samplers"] if s.unit == 2), None)
    if not binding or not sampler:
        return False
    fmt = binding.fmt or suite["textures"][binding.texture].fmt
    if fmt != meta.get("fmt", fmt) or fmt not in FORMATS or FORMATS[fmt][1] != "float":
        return False
    # Vulkan Sampling quantizes subtexel and mip weights. Budget one fixed-point
    # step for filtering, half an 8-bit step for normalized point decoding,
    # and a separate bound for compressed and nonlinear conversions.
    word = sampler.regs[0]
    xy = (word >> 9) & 0x3F
    linear_z = (word >> 15) & 3 == 2
    mip_aniso = (word >> 17) & 0x1F
    if op == "GET_LOD":
        absolute = 1 / 255
    elif op in ("GET_GRADIENTS_H", "GET_GRADIENTS_V"):
        absolute = 0
    elif op in ("LD", "GATHER4", "SAMPLE") or op.startswith("SAMPLE_"):
        if op.startswith("SAMPLE") and (xy or linear_z or mip_aniso or op.startswith("SAMPLE_C")):
            absolute = 1 / 63 if fmt in (0x08, 0x0A, 0x0B, 0x0C) else 1 / 255
        elif is_block_compressed(fmt) or fmt & 0x400:
            absolute = 1 / 128
        else:
            absolute = 0 if fmt & 0x800 else 1 / 512
    else:
        return False
    return all(float_equal(x, y, 0 if absolute else BASIC_ULP, absolute)
               for x, y in zip(ref, got, strict=True))


# Per-word UNORM field widths, least significant first. The fixture pads each
# pixel to four words. Padding and any additional readbacks must stay exact.
UNORM = {0x1A: (8, 8, 8, 8), 0x41A: (8, 8, 8, 8), 0x19: (10, 10, 10, 2),
         0x1B: (2, 10, 10, 10), 0x1F: (16, 16)}


def color_equal(meta, ref, got):
    fmt = meta.get("target_format")
    if meta.get("depth_format") or meta.get("samples") != 1 or ref[1:] != got[1:]:
        return False
    if fmt == 0x823:
        return all(float_equal(x, y, BASIC_ULP) for x, y in zip(ref[0], got[0], strict=True))
    if fmt not in UNORM:
        return False
    for i, (x, y) in enumerate(zip(ref[0], got[0], strict=True)):
        if x == y:
            continue
        if i % 4 >= (2 if fmt == 0x1F else 1):
            return False
        for width in UNORM[fmt]:
            mask = (1 << width) - 1
            if abs((x & mask) - (y & mask)) > 1:
                return False
            x >>= width
            y >>= width
    return True


def stride_choices(data, step):
    # The stride fixture exports the vertex ID and a second vec4 at offset four.
    choices = defaultdict(set)
    for vertex in range(16):
        record = (vertex, 0, 0, 0) + unpack_from(">4I", data, vertex * 16)
        for lane, value in enumerate(record):
            choices[vertex * step + lane].add(value)
    return choices


class Policy:
    def __init__(self, evidence):
        self.findings = {}
        self.variable = defaultdict(set)
        ids = {}
        with (evidence / "ledger.csv").open(newline="") as stream:
            for row in csv.DictReader(stream):
                key = row["suite"], int(row["index"])
                if key in self.findings or row["id"] in ids:
                    raise ValueError("duplicate case in evidence")
                ids[row["id"]] = key
                self.findings[key] = row["name"], row["finding"]
        with (evidence / "variable-words.csv").open(newline="") as stream:
            for row in csv.DictReader(stream):
                key = ids[row["id"]]
                pos = int(row["word_index"])
                if self.findings[key][1] != "Variable on GX2" or pos < 0 or pos in self.variable[key]:
                    raise ValueError("invalid variable position")
                self.variable[key].add(pos)
        if not ids or set(self.variable) != {k for k, (_, v) in self.findings.items() if v == "Variable on GX2"}:
            raise ValueError("incomplete evidence")

    def score(self, suite_name, index, suite, case, meta, console, host, notes):
        key = suite_name, index
        name, finding = self.findings.get(key, (case["name"], None))
        if name != case["name"]:
            raise ValueError(f"{key}: evidence case changed")
        if host["status"] or console["status"]:
            return "Blocked"
        ref = observable(case, meta, console)
        got = observable(case, meta, host)
        if notes or meta.get("timing") or finding == "Suite context":
            return "Review"
        if finding == "Variable on GX2":
            positions = self.variable[key]
            if ref[0] or any(not isinstance(part, bytes) for part in ref[1:]):
                raise ValueError(f"{key}: expected stream readback")
            a, b = ([word for word, in iter_unpack("<I", b"".join(parts[1:]))] for parts in (ref, got))
            if max(positions) >= len(a):
                raise ValueError(f"{key}: variable word outside readback")
            if any(x != y and p not in positions for p, (x, y) in enumerate(zip(a, b, strict=True))):
                return "Mismatch"
            if name.startswith("stride_"):
                choices = stride_choices(suite["blobs"][case["slots"][0].blob], int(name.split("_")[1]))
                if any(b[p] not in choices[p] for p in positions):
                    return "Mismatch"
            return "Review"
        if ref == got:
            return "Exact match"
        family = suite_name.removeprefix("holdout_")
        if family in ("alu", "alu_gaps") and alu_equal(case, meta, ref, got):
            return "Equivalent"
        if (family in ("tex_format", "tex_filter", "tex_address", "tex_inst", "tex_risky")
                and texture_equal(suite, case, meta, ref, got)):
            return "Equivalent"
        if suite_name in ("blend", "packed_export", "float_export") and color_equal(meta, ref, got):
            return "Equivalent"
        return "Mismatch"
