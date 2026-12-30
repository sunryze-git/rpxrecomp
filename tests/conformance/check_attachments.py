#!/usr/bin/env python3
"""Validate GX2 attachment controls independently of Vulkan output."""

import argparse
import json
import operator
from pathlib import Path
import struct

from gen_attachments import DST, SRC
import latte as l
from matrix import results


def load(folder, name):
    path = folder / name
    suite = l.read_suite(path.with_suffix(".suite"))
    manifest = json.loads(path.with_suffix(".json").read_text())
    if manifest["crc"] != suite["crc"] or manifest["suite"] != name:
        raise ValueError(f"{name}: wrong manifest")
    rows = results(path.with_suffix(".result"), suite)
    if not rows:
        raise ValueError(f"{name}: empty capture")
    for case, meta, row in zip(suite["cases"], manifest["cases"], rows, strict=True):
        if case["name"] != meta["name"] or row["status"] or len(row["target"]) != 4096:
            raise ValueError(f"{case['name']}: invalid capture")
        yield meta, tuple(row["target"])


def compare(func, a, b):
    if func in ("never", "always"):
        return func == "always"
    return getattr(operator, func)(a, b)


def solid(meta, words, color):
    if words != tuple(map(l.f32, color)) * 1024:
        raise ValueError(f"{meta['name']}: expected solid {color}")


def blend(meta):
    out = []
    for k, (s, d) in enumerate(zip(SRC, DST)):
        factors = (0, 1, s, 1 - s, SRC[3], 1 - SRC[3], DST[3], 1 - DST[3], d, 1 - d)
        a, b = meta["factors"]
        x, y = s * factors[a], d * factors[b]
        v = (x + y, x - y, min(s, d), max(s, d), y - x)[meta["operation"]]
        out.append(s if k == 3 and meta["category"] == "separate alpha" else v)
    return out


def check_depth(folder):
    precision = {}
    for m, words in load(folder, "depth"):
        if "delta" in m:
            key = m["depth_format"], m["delta"]
            if words == tuple(map(l.f32, SRC)) * 1024:
                precision.setdefault(key, []).append(m["comparison"])
            else:
                solid(m, words, DST)
                precision.setdefault(key, [])
            continue
        passed = not m["write"] if "write" in m else compare(m["comparison"], m["layers"][1][1], 0.5)
        solid(m, words, SRC if passed else DST)
    for (fmt, delta), winners in precision.items():
        if len(winners) != 1 or (not delta and winners != ["eq"]):
            raise ValueError(f"depth {fmt:x} at {delta}: inconsistent comparisons {winners}")
    for m, words in load(folder, "stencil"):
        if "comparison" in m:
            passed = compare(m["comparison"], m["reference"], 0x55)
        else:
            passed = m.get("reference", m["expected"]) == m["expected"]
        solid(m, words, SRC if passed else DST)
    for m, words in load(folder, "fragment_depth"):
        z = 0.5 * (m["clip_z"] + 1)
        for i in range(1024):
            expected = (i % 32 + 0.5, i // 32 + 0.5, z, 1)
            if words[4 * i : 4 * i + 4] != tuple(map(l.f32, expected)):
                raise ValueError(f"{m['name']}: unexpected position at pixel {i}")


def packed_control(fmt, color):
    # Black, white and the asymmetric source are exactly representable as half floats.
    if fmt == 0x820:
        return struct.pack("<4e", *color)
    if fmt == 0x816:
        r, g, b = struct.unpack("<3H", struct.pack("<3e", *color[:3]))
        return struct.pack("<I", (r >> 4) | (g >> 4) << 11 | (b >> 5) << 22)
    if fmt in (0x19, 0x1B):
        r, g, b, a = (round(c * m) for c, m in zip(color, (1023, 1023, 1023, 3)))
        bits = r | g << 10 | b << 20 | a << 30 if fmt == 0x19 else a | b << 2 | g << 12 | r << 22
        return struct.pack("<I", bits)
    if fmt == 0x41A:
        color = [1.055 * c ** (1 / 2.4) - 0.055 if c else 0 for c in color[:3]] + [color[3]]
    scale = {0x1A: 255, 0x21A: 127, 0x41A: 255, 0x1F: 65535}[fmt]
    return struct.pack("<4H" if scale == 65535 else "<4B", *(round(c * scale) for c in color))


def check_colors(folder):
    for m, words in load(folder, "blend"):
        solid(m, words, blend(m))
    for m, words in load(folder, "float_export"):
        color, _, state, _ = m["layers"][1]
        mask = state[0][2]
        solid(m, words, [c if mask & (1 << i) else DST[i] for i, c in enumerate(color)])
    images = {}
    for m, words in load(folder, "color_layout"):
        if len(set(words[::4])) != 2 or images.setdefault(m["target_format"], words) != words:
            raise ValueError(f"{m['name']}: layout or synchronization changed the image")
    for m, words in load(folder, "packed_export"):
        n = 2 if m["target_format"] in (0x820, 0x1F) else 1
        if words != words[:4] * 1024 or any(words[n:4]) or words[:n] == (l.SENTINEL,) * n:
            raise ValueError(f"{m['name']}: invalid packed output")
        color = tuple(m["layers"][1][0])
        if "operation" not in m and color in ((0,) * 4, (1,) * 4, SRC):
            expected = packed_control(m["target_format"], color)
            if struct.pack("<4I", *words[:4]) != expected.ljust(16, b"\0"):
                raise ValueError(f"{m['name']}: incorrect packed channels")


def check_msaa(folder):
    edges = {}
    for m, words in load(folder, "msaa"):
        samples = m["samples"]
        levels = [0xFF000000 | (round(255 * i / samples) * 0x010101) for i in range(samples + 1)]
        pixels = words[::4]
        if not set(pixels) <= set(levels) or any(any(words[i::4]) for i in (1, 2, 3)):
            raise ValueError(f"{m['name']}: unexpected resolved pixel")
        if "sample_mask" in m:
            if set(pixels) != {levels[m["sample_mask"].bit_count()]}:
                raise ValueError(f"{m['name']}: unexpected sample mask result")
        elif m["category"] == "multisample edge":
            edges.setdefault(samples, set()).update(pixels)
        elif len(m["layers"][1][3]) == 4:
            if set(pixels) != {levels[-1]}:
                raise ValueError(f"{m['name']}: incomplete full-screen resolve")
        elif len(set(pixels)) < 3:
            raise ValueError(f"{m['name']}: missing partial coverage")
    for n in (2, 4):
        if len(edges.get(n, set())) != n + 1:
            raise ValueError(f"{n}x edge sweep missed coverage levels")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("console", type=Path)
    folder = parser.parse_args().console
    check_depth(folder)
    check_colors(folder)
    check_msaa(folder)
    print("GX2 attachment controls passed")


if __name__ == "__main__":
    main()
