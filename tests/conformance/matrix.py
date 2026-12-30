#!/usr/bin/env python3
"""Build an offline GX2 comparison from BASE/console/*.{suite,json,result} and
BASE/<driver>/<driver>-direct/*.result. A run recorded while there was a GLSL emitter also holds
<driver>-shaderc, which is read too. Keep matrix-data beside matrix.html.
"""

import argparse
import base64
import contextlib
import gzip
import json
import sqlite3
import struct
import tempfile
from collections import defaultdict
from pathlib import Path

import compare
import compare_tex
import compare_vtx
import latte

DRIVERS = ("radv", "anv", "turnip", "lavapipe")
EMITTERS = ("direct", "shaderc")
CONFIGS = [f"{d}_{e}" for d in DRIVERS for e in EMITTERS]


def configurations(names=()):
    """The configurations of a run, given any names in it. Only older runs have shaderc ones."""
    emitters = EMITTERS if any(name.endswith("shaderc") for name in names) else EMITTERS[:1]
    return [f"{d}_{e}" for d in DRIVERS for e in emitters]


def recorded(root):
    return configurations(path.name for path in root.glob("*/*"))


def results(path, suite):
    if not path.exists():
        return [None] * len(suite["cases"])
    read = latte.read_vtx_results if suite.get("version") == 3 else latte.read_results
    data = read(path)
    if data["crc"] != suite["crc"] or len(data["cases"]) != len(suite["cases"]):
        raise ValueError(f"{path}: suite CRC or case count differs")
    for case, result in zip(suite["cases"], data["cases"]):
        if result["status"]:
            continue
        if any(case[k] != result[k] for k in ("width", "height")):
            raise ValueError(f"{path}: wrong dimensions for {case['name']}")
        if len(result.get("readback", b"")) != sum(n for _, _, n in case.get("readbacks", [])):
            raise ValueError(f"{path}: wrong readback size for {case['name']}")
    return data["cases"]


def readback_text(chunk):
    return " ".join(chunk[i : i + 4][::-1].hex() for i in range(0, len(chunk), 4))


def samples(suite, case, meta, outputs):
    width = case["width"]
    tex = compare_tex.Inputs(suite, case, meta) if "bindings" in case else None
    targets = [r.get("words", r.get("target")) if r else None for r in outputs]
    for p in range(width * case["height"]):
        x, y = p % width, p // width
        desc = f"({x},{y})"
        if tex:
            desc += " " + tex.describe(x, y, width)
        elif "blobs" in case:
            desc += " " + compare.inputs_at(suite, case, p)
        yield desc, [struct.pack(">4I", *t[p * 4 : p * 4 + 4]).hex(" ", 4) if t else None for t in targets]

    regions = [compare_vtx.region_kind(r) for r in meta.get("regions", [])]
    reads = case.get("readbacks", [])
    pos = 0
    for (label, kind, stride), (_, _, size) in zip((r for r in regions if r[1] != "target"), reads, strict=True):
        chunks = [r["readback"][pos : pos + size] if r else None for r in outputs]
        pos += size
        if kind == "query":
            yield label, [str(compare_vtx.query_counts(c)) if c else None for c in chunks]
            continue
        if kind == "stream":
            names = compare_vtx.lane_names(meta, stride // 4)
        for offset in range(0, size, 16):
            desc = f"{label} +{offset}"
            if kind == "stream":
                vertex, word = divmod(offset // 4, stride)
                desc = f"vertex {vertex} {names[word // 4]}"
            yield desc, [readback_text(c[offset : offset + 16]) if c else None for c in chunks]


def setup(db, configs):
    db.execute(
        "CREATE TABLE cases(id INTEGER PRIMARY KEY, suite, case_index, case_name, category, manifest, "
        "inputs, statuses, notes, UNIQUE(suite, case_index))"
    )
    db.execute("CREATE TABLE resources(suite, blob, data BLOB, PRIMARY KEY(suite, blob))")
    db.execute(f"CREATE TABLE samples(case_id, input, gx2, {', '.join(configs)})")
    flags = [f"{cfg} = gx2 AS {cfg}_equals_gx2" for cfg in configs]
    for d in DRIVERS:
        matches = " AND ".join(f"{cfg} = gx2" for cfg in configs if cfg.startswith(d + "_"))
        flags.append(f"({matches}) AS {d}_equals_gx2")
    db.execute(
        f"CREATE VIEW matrix AS SELECT cases.*, samples.*, {', '.join(flags)} "
        "FROM samples JOIN cases ON cases.id = samples.case_id"
    )


def add_suite(db, base, path, index, configs):
    name = path.stem
    suite = latte.read_suite(path)
    manifest = json.loads(path.with_suffix(".json").read_text())
    if manifest["suite"] != name or manifest["crc"] != suite["crc"]:
        raise ValueError(f"{name}: manifest does not match suite")
    if suite.get("version") in (2, 3):
        blobs = suite["blobs"] if "blobs" in suite else [t.data for t in suite["textures"]]
        db.executemany("INSERT INTO resources VALUES (?,?,?)", ((name, i, b) for i, b in enumerate(blobs)))
    paths = [path.with_suffix(".result")]
    for cfg in configs:
        driver, emitter = cfg.split("_")
        paths.append(base / driver / f"{driver}-{emitter}" / paths[0].name)
    data = [results(p, suite) for p in paths]
    notes = [compare.read_notes(p.with_suffix(".notes")) for p in paths[1:]]
    for n, (case, meta) in enumerate(zip(suite["cases"], manifest["cases"], strict=True)):
        if case["name"] != meta["name"]:
            raise ValueError(f"{name}: case {n} does not match manifest")
        category = meta.get("category", meta.get("kind"))
        fields = ("slots", "streams", "divisors", "fetch", "ops", "readbacks", "bindings", "samplers")
        inputs = {k: case[k] for k in fields if k in case}
        if "slots" in case:
            inputs["vertex_bytes"] = {
                s.blob: suite["blobs"][s.blob].hex() for s in case["slots"] if s.blob != latte.NO_BLOB
            }
        if "bindings" in case:
            inputs["textures"] = {
                b.texture: {k: v for k, v in vars(suite["textures"][b.texture]).items() if k != "data"}
                for b in case["bindings"]
            }
        inputs = json.dumps(inputs, default=vars)
        outputs = [d[n] for d in data]
        statuses = [r["status"] if r else None for r in outputs]
        outputs = [r if r and not r["status"] else None for r in outputs]
        messages = {cfg: log[n] for cfg, log in zip(configs, notes) if n in log}
        ident = len(index)
        db.execute(
            "INSERT INTO cases VALUES (?,?,?,?,?,?,?,?,?)",
            (
                ident,
                name,
                n,
                case["name"],
                category,
                json.dumps(meta),
                inputs,
                json.dumps(statuses),
                json.dumps(messages),
            ),
        )
        rows = []
        counts = [0] * len(configs)
        for desc, values in samples(suite, case, meta, outputs):
            gx2 = values[0]
            for i, value in enumerate(values[1:]):
                if gx2 is not None and value is not None and value != gx2:
                    counts[i] += 1
            rows.append((ident, desc, *values))
        if not rows:
            rows.append((ident, "case", *([None] * len(outputs))))
        db.executemany(f"INSERT INTO samples VALUES ({','.join('?' * (3 + len(configs)))})", rows)
        payload = json.dumps([meta, messages, rows, inputs], separators=(",", ":")).encode()
        encoded = base64.b64encode(gzip.compress(payload, compresslevel=1)).decode()
        (base / "matrix-data" / f"{ident}.js").write_text(f'loadCase({ident},"{encoded}")')
        index.append([ident, name, category, case["name"], counts, statuses, len(rows)])


def summary(index, hangs, configs):
    groups = defaultdict(list)
    for row in index:
        groups[row[1], "All"].append(row)
        groups[row[1], row[2]].append(row)
    lines = [
        "# GX2 baseline",
        "",
        "Cells show mismatching cases / mismatching tuples / unavailable cases.",
        "Exact comparisons include background, missing channels and timing-dependent draws. "
        "Stream queries use decoded counter deltas. Errors and absent results are unavailable.",
        "",
        *[f"- {name} hangs on console" for name in hangs],
        "",
        "| Suite | Category | Cases | " + " | ".join(configs) + " |",
        "|" + "---|" * (3 + len(configs)),
    ]
    for (suite, category), rows in sorted(groups.items()):
        cells = []
        for i in range(len(configs)):
            counts = [r[4][i] for r in rows]
            missing = sum(r[5][0] != 0 or r[5][i + 1] != 0 for r in rows)
            cells.append(f"{sum(bool(c) for c in counts)} / {sum(counts)} / {missing}")
        lines.append(f"| {suite} | {category} | {len(rows)} | " + " | ".join(cells) + " |")
    return "\n".join(lines) + "\n"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("base", type=Path)
    base = parser.parse_args().base
    paths = sorted((base / "console").glob("*.suite"))
    if not paths:
        parser.error("no suites in BASE/console")
    (base / "matrix-data").mkdir(exist_ok=True)
    configs = recorded(base)
    index, hangs = [], []
    with tempfile.NamedTemporaryFile(dir=base, suffix=".sqlite", delete=False) as temp:
        temp_path = Path(temp.name)
    db = sqlite3.connect(temp_path)
    try:
        with db:
            setup(db, configs)
            for path in paths:
                if path.stem.endswith("_hang"):
                    hangs.append(path.stem)
                    continue
                print(path.stem, flush=True)
                add_suite(db, base, path, index, configs)
            db.execute("CREATE INDEX by_case ON samples(case_id)")
        db.close()
        temp_path.replace(base / "matrix.sqlite")
    except BaseException:
        with contextlib.suppress(Exception):
            db.close()
        temp_path.unlink(missing_ok=True)
        raise
    (base / "summary.md").write_text(summary(index, hangs, configs))
    emitters = json.dumps(EMITTERS[: len(configs) // len(DRIVERS)])
    page = HTML.replace("EMITTERS_JSON", emitters).replace("INDEX_JSON", json.dumps(index).replace("<", "\\u003c"))
    (base / "matrix.html").write_text(page)


HTML = """<!doctype html>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>GX2 conformance matrix</title>
<style>
body{font:15px system-ui;margin:2rem;color:#182d3a;background:#f6f8fa}
select,button{padding:.5rem;margin:.25rem;border:1px solid #a1b1c0;border-radius:5px;background:white}
select{max-width:95%}table{border-collapse:collapse;width:100%;background:white}
td,th{padding:.55rem;text-align:left;border-bottom:1px solid #dfe6ea;vertical-align:top}
th{position:sticky;top:0;background:#17374b;color:white}
td{font:13px monospace;min-width:13ch}td:first-child{min-width:26ch}
td div{padding:.3rem}.bad{background:#ffd9c9;color:#8a2600}.missing{color:#65727b}
pre{white-space:pre-wrap;overflow-wrap:anywhere}#nav{margin:1rem 0}
</style>
<h1>GX2 conformance matrix</h1>
<p>Highlighted values differ from GX2. Words are hexadecimal. <span id="order"></span></p>
<label>Suite <select id="suite"></select></label>
<label>Category <select id="category"></select></label>
<label>Mismatch <select id="driver"><option value="">All rows</option>
<option value="0">RADV</option><option value="1">ANV</option>
<option value="2">Turnip</option><option value="3">lavapipe</option></select></label>
<p><label>Case <select id="cases"></select></label></p>
<details><summary>Manifest, inputs and host notes</summary><pre id="meta"></pre></details>
<div id="nav"><button id="prev">Previous</button><span id="count"></span><button id="next">Next</button></div>
<table><thead><tr><th>Input</th><th>GX2</th><th>RADV</th><th>ANV</th><th>Turnip</th><th>lavapipe</th></tr></thead>
<tbody id="body"></tbody></table>
<script>
const index = INDEX_JSON;
const emitters = EMITTERS_JSON;
const per = emitters.length;
const el = id => document.getElementById(id);
const suite = el('suite'), category = el('category'), driver = el('driver'), cases = el('cases');
let rows = [], start = 0;
const size = 100;
if (per > 1) el('order').textContent = 'Each driver shows ' + emitters.join(' above ') + '.';
function options(select, values) {
  select.replaceChildren(new Option('All', ''));
  for (const v of [...new Set(values)].sort()) select.add(new Option(v, v));
}
function matches(row) {
  return !suite.value || suite.value === row[1];
}
function chooseSuite() {
  options(category, index.filter(matches).map(r => r[2]));
  filter();
}
function filter() {
  const old = cases.value;
  cases.replaceChildren();
  const i = Number(driver.value) * per;
  const items = document.createDocumentFragment();
  for (const [id,s,c,name,diffs,status,n] of index) {
    if (!matches(index[id]) || (category.value && c !== category.value)) continue;
    if (driver.value && !diffs.slice(i, i+per).some(Boolean)) continue;
    const label = s + ' / ' + c + ' / ' + name + ' (' + n + ')' + (status.some(x => x !== 0) ? ' [unavailable]' : '');
    items.append(new Option(label, id, false, old === String(id)));
  }
  cases.append(items);
  chooseCase();
}
function chooseCase() {
  rows = [];
  start = 0;
  render();
  el('meta').textContent = '';
  if (!cases.value) return;
  el('count').textContent = 'Loading…';
  const script = document.createElement('script');
  script.src = 'matrix-data/' + cases.value + '.js';
  script.onerror = () => el('count').textContent = 'Cannot load ' + script.src;
  script.onload = () => script.remove();
  document.head.append(script);
}
async function loadCase(id, text) {
  const bytes = Uint8Array.from(atob(text), ch => ch.charCodeAt(0));
  const stream = new Blob([bytes]).stream().pipeThrough(new DecompressionStream('gzip'));
  const [meta, notes, data, inputs] = await new Response(stream).json();
  if (cases.value !== String(id)) return;
  el('meta').textContent = JSON.stringify({meta, inputs: JSON.parse(inputs), notes}, null, 2);
  const i = 3 + Number(driver.value) * per;
  rows = driver.value ? data.filter(r => r[2] !== null &&
    r.slice(i, i+per).some(v => v !== null && v !== r[2])) : data;
  render();
}
function render() {
  const body = el('body');
  body.replaceChildren();
  el('prev').disabled = !start;
  el('next').disabled = start + size >= rows.length;
  el('count').textContent = rows.length ? (start+1) + '–' + Math.min(start+size, rows.length) +
    ' of ' + rows.length + ' tuples' : 'No matching rows';
  for (const [id,input,gx2,...values] of rows.slice(start,start+size)) {
    const tr = body.insertRow();
    tr.insertCell().textContent = input;
    tr.insertCell().textContent = gx2 ?? 'Unavailable';
    for (let i=0; i<values.length; i+=per) {
      const cell = tr.insertCell();
      for (const [k, emitter] of emitters.entries()) {
        const div = document.createElement('div'), v = values[i+k];
        div.textContent = v ?? 'Unavailable';
        div.title = emitter;
        div.className = v === null ? 'missing' : gx2 !== null && v !== gx2 ? 'bad' : '';
        cell.append(div);
      }
    }
  }
}
el('prev').onclick = () => {start -= size; render()};
el('next').onclick = () => {start += size; render()};
suite.onchange = chooseSuite;
category.onchange = driver.onchange = filter;
cases.onchange = chooseCase;
options(suite, index.map(r => r[1]));
chooseSuite();
</script>"""

if __name__ == "__main__":
    main()
