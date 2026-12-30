#!/usr/bin/env python3
"""Generate raw Vulkan image and vertex jobs from the input bytes of the baseline."""

import argparse
import json
from pathlib import Path
import xml.etree.ElementTree as ET

import latte


def formats(registry):
    xml = ET.parse(registry)
    ids = {e.get("name"): int(e.get("value")) for e in xml.findall("./enums[@name='VkFormat']/enum[@value]")}
    ids.update(
        VK_FORMAT_A1B5G5R5_UNORM_PACK16=1000470000,
        VK_FORMAT_A4B4G4R4_UNORM_PACK16=1000340001,
        VK_FORMAT_A4R4G4B4_UNORM_PACK16=1000340000,
    )
    for el in xml.findall("./formats/format"):
        name = el.get("name")
        value = ids.get(name, 0)
        if not (1 <= value <= 109 or value in (122, 123, 1000470000, 1000340000, 1000340001) or 131 <= value <= 142):
            continue
        numeric = el.find("component").get("numericFormat")
        kind = numeric.lower() if numeric in ("UINT", "SINT") else "float"
        yield name, value, kind, int(el.get("blockSize")), el.get("compressed") == "BC"


def swizzles(binding, fmt):
    # Vulkan component selectors 1 and 2 mean zero and one, 3 through 6 mean RGBA.
    n = latte.format_channels(fmt)
    channels = [(binding.comp_map >> i) & 7 for i in (24, 16, 8, 0)]
    for swap in (False, True):

        def select(c):
            if c >= 4:
                return c - 3
            c %= n
            if swap and c in (0, 2):
                c = 2 - c
            return 3 + c

        yield "".join(str(select(c)) for c in channels)


def generate(base, out, registry):
    out.mkdir(parents=True)
    candidates = list(formats(registry))
    jobs = []
    vertices = bytearray()
    spans = []
    for name in ("vtx_format", "vtx_risky", "vtx_layout", "vtx_index", "vtx_export"):
        suite = latte.read_suite(base / "console" / (name + ".suite"))
        for i, case in enumerate(suite["cases"]):
            if name != "vtx_format" and not case["name"].startswith(("format_", "resource_", "fetch_gpr", "vs_fetch")):
                continue
            blob = suite["blobs"][case["slots"][0].blob]
            if len(blob) != 1024 or case["ops"][:6] != [latte.OP_ATTRIB, 0, 0, 0, 1024, 16]:
                raise ValueError(case["name"])
            spans.append([name, i, len(vertices)])
            vertices.extend(blob)
    (out / "vertices").write_bytes(vertices)
    (out / "spans.json").write_text(json.dumps(spans))
    for name, value, kind, size, bc in candidates:
        if not bc:
            jobs.append(["vertices", "vertex", kind, value, 0, 0, len(vertices) // 16, 1, "0000", name, None])

    suite = latte.read_suite(base / "console/tex_format.suite")
    manifest = json.loads((base / "console/tex_format.json").read_text())
    if manifest["crc"] != suite["crc"]:
        raise ValueError("tex_format manifest differs")
    for i, (case, meta) in enumerate(zip(suite["cases"], manifest["cases"], strict=True)):
        (binding,) = [b for b in case["bindings"] if b.unit == 2]
        t = suite["textures"][binding.texture]
        blob = f"texture{binding.texture}"
        (out / blob).write_bytes(t.data)
        op = "load" if meta["op"] == "LD" else "linear" if case["name"].startswith("SAMPLE linear") else "point"
        for name, value, kind, size, bc in candidates:
            if size * 8 != latte.format_bits(t.fmt) or bc != latte.is_block_compressed(t.fmt) or kind != meta["result"]:
                continue
            if op == "linear" and kind != "float":
                continue
            if "SCALED" in name:
                continue
            for swizzle in sorted(set(swizzles(binding, t.fmt))):
                jobs.append([blob, op, kind, value, t.width, t.height, case["width"], case["height"], swizzle, name, i])
    (out / "index.json").write_text(json.dumps(jobs))
    with (out / "jobs").open("w") as f:
        for i, job in enumerate(jobs):
            print(i, *job[:9], file=f)
    print(len(spans), "vertex inputs,", len(jobs), "jobs")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("base", type=Path)
    parser.add_argument("out", type=Path)
    parser.add_argument("--registry", type=Path, default=Path("/usr/share/vulkan/registry/vk.xml"))
    args = parser.parse_args()
    generate(args.base, args.out, args.registry)
