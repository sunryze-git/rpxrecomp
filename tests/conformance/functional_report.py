"""Write a compact HTML summary and CSV for functional regression rows."""

import csv
import html
from collections import Counter
from pathlib import Path

from functional import HARDWARE_DRIVERS, PASS


FIELDS = ["config", "suite", "index", "category", "name", "before", "after", "state",
          "fixed_samples", "lost_samples", "changed_misses", "new_notes"]
VERDICTS = ["Exact match", "Equivalent", "Review", "Mismatch", "Blocked"]
RANK = {verdict: rank for rank, verdict in enumerate(VERDICTS)}


def _number(row, key):
    try:
        return int(row.get(key, 0) or 0)
    except (TypeError, ValueError) as exc:
        raise ValueError(f"invalid {key}: {row.get(key)!r}") from exc


def _cell(value):
    return html.escape(str(value if value is not None else ""), quote=True)


def hardware(row):
    return row["config"].partition("_")[0] in HARDWARE_DRIVERS


def worst_cases(rows):
    grouped = {}
    for row in rows:
        key = (row["suite"], row["index"])
        previous = grouped.setdefault(key, row.copy())
        for field in ("before", "after"):
            previous[field] = max(previous[field], row[field], key=RANK.get)
    return list(grouped.values())


def summary(title, rows):
    cases = worst_cases(rows)
    before = sum(row["before"] in PASS for row in cases)
    after = sum(row["after"] in PASS for row in cases)
    gained = sum(row["before"] not in PASS and row["after"] in PASS for row in cases)
    lost = sum(row["before"] in PASS and row["after"] not in PASS for row in cases)
    verdict_counts = Counter(row["after"] for row in cases)
    totals = {key: sum(int(row[key]) for row in rows)
              for key in ("fixed_samples", "lost_samples", "changed_misses", "new_notes")}
    bars = "".join(
        f'<div class="barrow"><span>{_cell(v)}</span><div class="track"><i class="v{RANK[v]}" '
        f'style="width:{(100 * verdict_counts[v] / max(1, len(cases))):.1f}%"></i></div>'
        f'<b>{verdict_counts[v]}</b></div>' for v in reversed(VERDICTS))
    configs = ", ".join(sorted({row["config"] for row in rows}))
    return f'''<h2>{title}</h2><div class="muted">{len(cases)} cases · {len(rows)} recorded rows · {_cell(configs)}</div>
<section class="cards">
<div class="card"><strong>{totals['fixed_samples']}</strong><span>Fixed samples</span></div>
<div class="card"><strong>{totals['lost_samples']}</strong><span>Lost samples</span></div>
<div class="card"><strong>{totals['changed_misses']}</strong><span>Changed misses for review</span></div>
<div class="card"><strong>{totals['new_notes']}</strong><span>New notes</span></div></section>
<section class="grid"><div class="panel"><h2>Worst verdict per case</h2>{bars}</div>
<div class="panel"><h2>Functional passes</h2><p>Passing cases across the selected configurations changed from {before} to {after}. Functional gains: {gained}. Functional losses: {lost}.</p>
<p>Sample counts track exact differences for each configuration, including equivalent results.</p></div></section>'''


def write_report(folder: Path, rows: list[dict], complete: bool, excluded=()):
    """Write progress.html and cases.csv from functional comparison rows."""
    folder = Path(folder)
    folder.mkdir(parents=True, exist_ok=True)
    normalized = []
    for source in rows:
        row = {field: source.get(field, "") for field in FIELDS}
        row["index"] = str(row["index"])
        for key in ("fixed_samples", "lost_samples", "changed_misses", "new_notes"):
            row[key] = str(_number(source, key))
        for key in ("before", "after"):
            if row[key] not in RANK:
                raise ValueError(f"unknown {key} verdict: {row[key]!r}")
        normalized.append(row)

    with (folder / "cases.csv").open("w", newline="", encoding="utf-8") as stream:
        writer = csv.DictWriter(stream, fieldnames=FIELDS)
        writer.writeheader()
        writer.writerows(normalized)

    devices = [row for row in normalized if hardware(row)]
    diagnostics = [row for row in normalized if not hardware(row)]
    sections = summary("Hardware", devices) if devices else ""
    if diagnostics:
        sections += summary("Software diagnostics", diagnostics)
    scope = ("Complete for the selected configurations and suites." if complete else
             "Partial coverage. Only recorded configurations and suites are included. "
             "Unrecorded cases are not counted as passing.")
    if excluded:
        scope += " Excluded " + ", ".join(f"{name}:{index}" for name, index in sorted(excluded)) + "."
    head = "".join(f"<th>{_cell(field.replace('_', ' ').title())}</th>" for field in FIELDS)
    body = "".join("<tr>" + "".join(f'<td>{_cell(row[field])}</td>' for field in FIELDS) + "</tr>"
                   for row in normalized)
    document = f'''<!doctype html>
<html lang="en"><meta charset="utf-8"><meta name="viewport" content="width=device-width">
<title>Functional regression report</title>
<style>
:root{{--ink:#202a35;--muted:#627181;--line:#dce3e8;--paper:#fff;--bg:#f3f6f8;--green:#25836a;--blue:#467aa5;--amber:#c28a24;--red:#ba514a;--dark:#555d68}}
*{{box-sizing:border-box}}body{{margin:0;background:var(--bg);color:var(--ink);font:14px/1.45 system-ui,sans-serif}}
main{{max-width:1180px;margin:28px auto;padding:0 20px}}h1{{font-size:24px;margin:0 0 6px}}h2{{font-size:16px;margin:0 0 14px}}
.muted{{color:var(--muted)}}.scope{{padding:12px 15px;background:#fff4d9;border:1px solid #efdfa9;border-radius:7px;margin:18px 0}}
.cards{{display:grid;grid-template-columns:repeat(4,minmax(130px,1fr));gap:10px;margin:16px 0}}
.card,.panel{{background:var(--paper);border:1px solid var(--line);border-radius:8px;padding:15px}}
.card strong{{display:block;font-size:25px}}.card span{{color:var(--muted)}}.grid{{display:grid;grid-template-columns:1fr 1fr;gap:12px}}
.barrow{{display:grid;grid-template-columns:115px 1fr 30px;align-items:center;gap:9px;margin:8px 0}}
.track{{height:11px;background:#edf1f4;border-radius:8px;overflow:hidden}}.track i{{display:block;height:100%;border-radius:8px}}
.v0{{background:var(--green)}}.v1{{background:var(--blue)}}.v2{{background:var(--amber)}}.v3{{background:var(--red)}}.v4{{background:var(--dark)}}
.search{{width:100%;padding:10px;border:1px solid var(--line);border-radius:6px;font:inherit;margin:14px 0}}
.tablewrap{{max-height:65vh;overflow:auto;background:white;border:1px solid var(--line);border-radius:8px}}table{{border-collapse:collapse;width:100%;font-size:12px;white-space:nowrap}}
th,td{{padding:8px 10px;text-align:left;border-bottom:1px solid var(--line)}}th{{position:sticky;top:0;background:#edf2f5}}tr:last-child td{{border:0}}
@media(max-width:700px){{.cards{{grid-template-columns:repeat(2,1fr)}}.grid{{grid-template-columns:1fr}}}}
</style><main><h1>Functional regression v2</h1>
<div class="scope">{_cell(scope)}</div>{sections}
<input id="q" class="search" type="search" placeholder="Search cases, suites, configurations…" aria-label="Search cases">
<div class="tablewrap"><table><thead><tr>{head}</tr></thead><tbody>{body}</tbody></table></div></main>
<script>document.getElementById('q').addEventListener('input',e=>{{const q=e.target.value.toLowerCase();document.querySelectorAll('tbody tr').forEach(r=>r.hidden=!r.textContent.toLowerCase().includes(q))}})</script></html>'''
    (folder / "progress.html").write_text(document, encoding="utf-8")
