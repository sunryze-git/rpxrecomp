#!/usr/bin/env python3
"""Check geometry output against ordinary draws of the same primitives on GX2."""

import argparse
from pathlib import Path

from check_attachments import load
import latte as l


def check(folder):
    rows = list(load(folder, "geometry"))
    controls = {m["name"]: words for m, words in rows if "control" not in m}
    masks = {}
    black = tuple(map(l.f32, (0, 0, 0, 1)))
    for m, words in rows:
        if "control" not in m:
            continue
        name = m["name"]
        if controls.pop(m["control"], None) != words:
            raise ValueError(f"{name}: geometry and ordinary draw differ")
        ink = tuple(map(l.f32, (0, 1, 0.25 if m["stride_dwords"] > 4 else 0, 1)))
        pixels = list(zip(*[words[i::4] for i in range(4)]))
        if set(pixels) - {black, ink} or black not in pixels:
            raise ValueError(f"{name}: unexpected colors")
        masks[name] = {i for i, pixel in enumerate(pixels) if pixel == ink}
        if not masks[name] and name != "degenerate" and not name.startswith("winding_"):
            raise ValueError(f"{name}: empty draw")
    if controls or len(masks) * 2 != len(rows):
        raise ValueError("unpaired geometry draws")
    if masks["degenerate"] or not masks["split_lines"] < masks["closed_lines"]:
        raise ValueError("unexpected degenerate triangle or missing line cut")
    for cull in (1, 2):
        pair = [masks[f"winding_{cull}_{reverse}"] for reverse in (0, 1)]
        if pair[cull - 1] != masks["triangle"] or pair[2 - cull]:
            raise ValueError("unexpected face selection")
    for size in range(1, 6):
        if len(masks[f"points_{size}"]) != 3 * size * size:
            raise ValueError(f"unexpected coverage for point size {size}")
    if masks["points_3"] != set().union(*(masks[f"point_{i}"] for i in range(3))):
        raise ValueError("wrong input vertex selection")
    for stride in (4, 8, 16):
        for kind in ("triangles", "strips"):
            if masks[f"two_{kind}_{stride}"] != masks["two_triangles_4"]:
                raise ValueError("coverage changed with ring layout")
    print(f"{len(masks)} geometry pairs passed")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("console", type=Path)
    check(parser.parse_args().console)
