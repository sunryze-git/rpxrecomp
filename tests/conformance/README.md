# Latte conformance suites

Bit-exact checks of the Latte shader path against a real console. A case is R700 shader
microcode, its register state and its inputs. Its result is the raw render target and, for vertex
cases, the memory the GPU wrote. The same suite file runs on the console through
`tests/homebrew/gx2_conformance.rpx` and on the host through the `conformance` mode of
`gx2_vk_raster_test`. `compare.py`, `compare_tex.py` and `compare_vtx.py` diff the two.

ALU suites use file version 1, texture and sampler suites version 2, and vertex fetch,
stream-out and raster suites version 3.

Run `python3 tests/conformance/gen_coverage.py OUT` to generate eight version 3 suites.
They cover subpixel edges, face selection, clipping, scissor and viewport bounds, masked
writes, integer logic, pixel export permutations, smooth interpolation, padded vertex
attributes, fragment coordinates, alpha comparisons and stream reuse. Partial draws paint
the full target first.
Compare all pixels, including the background. Repeat the suites in reverse order and check
both captures with `stability.py` before interpreting differences. Depth clipping here
tests the clip volume only. These suites do not attach a depth or stencil buffer.

Run `python3 tests/conformance/gen_attachments.py OUT` for depth, stencil, fragment depth,
blending, float and packed color exports, color layouts and 2x/4x multisample resolves.
Use the matching console and host runners. Run `python3 tests/conformance/check_attachments.py
CONSOLE` on the directory holding the suites, manifests and Wii U results. It checks
comparison outcomes, write masks, interpolation of depth, color arithmetic, tiled readback
and partial coverage independently of Vulkan. Repeat the captures before scoring them.
The depth and stencil tests observe which color reaches the target after each comparison.
They do not compare the underlying depth buffer bytes.

Run `python3 tests/conformance/gen_geometry.py OUT` for pairs of geometry shader and
ordinary draws. Each pair uses a triangle input to the geometry shader and draws the
expected points, lines or triangles directly in its control. The copy shader changes
the color so bypassing the geometry stages cannot reproduce a visible draw.
Run `python3 tests/conformance/check_geometry.py CONSOLE` on the Wii U capture to
check the pairs, point area, winding, strip cuts and ring strides before host comparison.

## Independent inputs

Run `python3 tests/conformance/holdout.py HOLDOUT/console` with a fresh directory.
The generator samples up to four cases per suite and category. It preserves draw settings
and changes selected operands, literal values, initial registers, image data, geometry or
attributes. MOVA address inputs are rotated within the original domain. Fixed controls
may still give the same answer. The known unstable linear-aligned BC1 draw is omitted.
Use the usual console launch order with risky suites last and vertex risk cases isolated
after a restart. Keep these captures separate from candidate searches.

After capture, run `python3 tests/conformance/validity.py BASE HOLDOUT`. The two CSVs
record the source index, uniform or sentinel targets and whether new inputs changed
the console output. A response establishes sensitivity to the stimulus only. It does
not prove opcode semantics or cover every case. The audit compares normalized queries
and deliberately keeps untouched target pixels.

## Repeatability

Run `python3 tests/conformance/stability.py BASE REPEAT` with a fresh set of results in
the same directory layout as the original matrix. Use `--hosts-only` for host replays of
the original console commands. Each configuration is compared with itself, including
untouched pixels and host notes. Stream-out query counters use per-draw differences.
Replay addresses and commands are excluded from output comparisons. The file hashes
in `REPEAT/stability.json` still cover the complete captures. Repeated host skips remain
unavailable. Changed outputs, statuses or notes and unsuccessful console cases fail the audit.

## Timed draws

Use a fresh output directory. Run the following from the repository root for each driver,
with `D` set to its matrix name and `ICD` to the matching driver manifest.

```sh
for round in measure-1 measure-2 measure-3; do
    RECOMP_LATTE_FRAME_STATS=1 RECOMP_CONFORMANCE_TIMINGS=1 \
        python3 tests/conformance/run_host.py build/recomp/tests/gx2_vk_raster_test \
        "$BASE/console" "$OUT/$round/$D" --driver "$D=$ICD" --suite alu --suite tex_format \
        --suite tex_filter --suite tex_address --suite tex_inst
done
```

Collect all three rounds under the same output directory, then run
`python3 tests/conformance/timings.py "$BASE" "$OUT"`. The report checks result and note
hashes before excluding failed or annotated cases. Only use suites where repeating a draw
on the same target preserves its output. The report separates the initial draw from
nine batches of eight identical draws and drops the first batch as warm-up. Driver caches
may persist. Initial use can include compilation but does not isolate it.

The CSV reports microseconds per draw. Recording includes the raster flush. Wall time
includes submission and waiting. GPU time covers the submitted commands, excluding the
separate background draw and final readback. These intervals overlap. The percentage
spread is the range of the three warm GPU medians divided by their median.
Compare the same case, emitter and driver across runs. Small targets and repeated state
make these measurements unsuitable for predicting game frame rates.

### Paired cache runs

Use a frozen matrix with both emitters on every driver. Prepare the reference hashes
once, then run the middle command separately for each driver with its own ICD.
The runner needs the test target built with the pipeline wrappers. Keep the inputs
and reference hashes identical across hosts. Copy the round directories back to
`OUT/DRIVER` before summarizing.

```sh
python3 tests/conformance/profile_report.py "$BASE" "$OUT" --prepare
python3 tests/conformance/profile_runs.py "$BIN" "$BASE/console" "$OUT/references.json" "$OUT/$D" "$D" "$ICD"
python3 tests/conformance/profile_report.py "$BASE" "$OUT"
```

Each of three rounds reverses the previous suite order and switches which emitter
runs first for each suite. Each pair uses a fresh Mesa cache directory and then
reuses it in a new process. Application pipeline caches stay disabled. A reused
directory does not guarantee a cache hit. Holdout and hang suites are omitted.
Each JSON line on standard output records a verified run and its total process
time including startup and file output. Save this stream for an execution log.

`builds.csv` sums time inside graphics pipeline creation and shaderc calls, including
work on background threads. These times can overlap. Compute-only draws can have
zero graphics pipeline calls. `cases.csv` separates two measurements in microseconds.
The five timed suites above use warm GPU time per draw. Version 3 measures elapsed
time across each case's display lists, including command processing and waits,
before explicit target readback. Each list runs once to preserve state changes.
Failed or annotated cases have no case timing. The other suites contribute build
times only. Spread is the range of round values divided by their median.

## Host-only native probes

Use a fresh output directory and a baseline with `matrix.sqlite`, the original console suites,
manifests and results, and both host emitters per driver. Keep all generated files outside Git.
These probes assume the layouts in the matching suite generators. Never run variants on console.

From the repo root, set `BASE` and `OUT` to absolute paths and build in the development shell.

```sh
make -C tests -f Makefile -f conformance/probes.mk format-probe draw-probe float-probe
BIN=$PWD/build/recomp/tests
cd tests/conformance
python3 search_variants.py "$BASE" "$OUT"
python3 format_jobs.py "$BASE" "$OUT/formats"
python3 draw_jobs.py "$BASE" "$OUT/draw-jobs"
python3 alu_jobs.py "$BASE" "$OUT/alu-jobs"
```

Use the same generated jobs on every machine. Select one ICD with `VK_DRIVER_FILES` and set
`D` to the driver name used by the matrix. The Vulkan 1.3 format probe uses maintenance5.
Draw probes require transform feedback and provoking vertex support.

```sh
(cd "$OUT/formats" && mkdir "$D" && "$BIN/gx2_format_probe" jobs "$D" > "$D/status")
for folder in draw-jobs alu-jobs; do
    (cd "$OUT/$folder" && mkdir "$D" && "$BIN/gx2_draw_probe" jobs "$D")
done
python3 run_host.py "$BIN/gx2_vk_raster_test" "$OUT/probes" "$OUT/variants" --driver "$D"
RECOMP_LATTE_FAST_MATH=1 python3 run_host.py "$BIN/gx2_vk_raster_test" "$BASE/console" \
    "$OUT/fast" --driver "$D" --suite alu --suite alu_gaps
for n in 2 4 8 16; do
    RECOMP_LATTE_ANISOTROPY=$n python3 run_host.py "$BIN/gx2_vk_raster_test" "$BASE/console" \
        "$OUT/aniso$n" --driver "$D" --suite tex_inst --suite tex_filter
done
```

For optional float controls use `gx2_float_probe` with `RECOMP_VK_HIDE=VK_KHR_maintenance5`
and `--suite alu`. Run a control in `$OUT/fp-control` with `GX2_FLOAT_MODE` unset, then each
supported float32 mode in `$OUT/fp-$GX2_FLOAT_MODE` (flush, preserve, special, rte, rtz).
Collect all driver directories under the original job folders and run
`python3 equivalence.py "$BASE" "$OUT"`. Use `--report-only` to reread an existing database.

`cases.csv` lists every baseline case. The baseline counts follow matrix configuration order.
`equivalence.sqlite` stores each candidate score in `trials`. Register probes use raw vertex
bytes. Draw probes isolate operations after byte-order conversion. Arithmetic probes use a
vertex shader and compare exported values, without testing predicate state or fragment execution.
An exact result applies only to that scope and input grid. Translator variants can still use
emulation. An unresolved case does not establish that emulation is necessary.

## Files

- `latte.py`: R700 ALU and CF assembler, pixel fixture, suite and result file formats.
- `gen_alu.py OUT`: writes `alu`, `alu_gaps` and `alu_hang` suites with a `.json` manifest each.
- `gen_tex.py OUT`: writes the `tex_format`, `tex_filter`, `tex_address`, `tex_inst`, `tex_tiling` and
  `tex_risky` suites with a `.json` manifest each (category, result type and notes per case).
- `run_host.py BINARY SUITE_DIR OUT`: runs suites per driver and emitter into `OUT/<driver>-<emitter>/`.
- `compare.py SUITE_DIR CONSOLE_DIR HOST_DIR REPORT`: writes a Markdown report for the ALU suites.
- `compare_tex.py SUITE_DIR CONSOLE_DIR HOST_DIR REPORT`: the same for the texture suites, with the
  largest absolute error and an error distribution for float results.
- `gen_vtx.py OUT`: writes the `vtx_format`, `vtx_layout`, `vtx_index`, `vtx_export`, `vtx_stream`,
  `vtx_risky` and `vtx_hang` suites with a `.json` manifest each (category and readback regions).
- `compare_vtx.py SUITE_DIR CONSOLE_DIR HOST_DIR REPORT`: the report for the vertex suites.

`alu` covers every translated OP2 and OP3 opcode, source modifiers, OMOD and CLAMP, PV/PS, literals
and constants 248-252. `alu_gaps` holds R700 opcodes the translator does not handle; the host skips
those draws and reports them in the `.notes` files. `alu_hang` holds PRED_SETGT_64, PRED_SETE_64
and PRED_SETGE_64, which hang the console GPU. Keep it out of normal console runs.

The texture suites cover every TEX instruction and its fields, every GX2 texture format (raw at
texel centers, point and bilinear), component maps, filter weights, LOD and mip selection,
anisotropy, clamp modes, borders, cube maps, arrays and depth compare. Coordinates come from
RGBA32UI textures on units 0 and 1, so both sides sample at the same bits; the texture under test
is on unit 2. `tex_risky` holds encodings GX2 does not define and the bilinear read of a
linear-aligned BC1 texture, which hangs the console GPU. That case runs last: after the first GPU
timeout the console skips the remaining draws of every suite and marks them with status 2.

The vertex suites cover every GX2 attribute format, endian swap and component select, raw fetch
fields (number format, signedness, SRF, mega fetch, constant fields), strides, offsets, buffer
bounds, index types and endians, primitive restart, base vertex and instance, instance divisors,
fetch index modes, primitive types, VS exports (position, params, point size, clip and cull
distances) and stream-out (buffers, strides, component masks, offsets, appends, overflow, saved
filled sizes, queries and `GX2DrawStreamOut`). Most cases stream R0 and the fetched registers out
of a draw with rasterization off, so one draw checks many vertices; raster cases read a 32x32
RGBA32UI target. `vtx_risky` holds encodings GX2 does not produce; run it alone after a
restart, since several of its raw formats read back differently when it follows the other vertex
suites. `vtx_hang` holds cases that hung the console GPU (and untried neighbors of them). Keep it
out of console runs.

## Formats

All words are little endian, the byte order the GPU reads from memory, so both runners copy them
unchanged.

Suite: `"GX2S"`, version, blob count, case count, 32-byte name. Each blob: GX2 surface format,
width, height, word count, words (a linear texture). Each case: 48-byte name, width, height, output
format, two blob indices (`0xFFFFFFFF` for none), 9 register words (see `PixelRegs`), word count,
pixel shader words.

Version 2 suite: `"GX2S"`, 2, texture count, case count, 32-byte name. Each texture: dimension,
GX2 surface format, width, height, depth, mip count, tile mode, byte count (8 words), then the
levels in linear-aligned layout padded to a whole word. Each case: 48-byte name, width, height,
output format, binding count, sampler count, 9 register words, the bindings (unit, texture index,
format override, first mip, mip count, first slice, slice count, component map), the samplers
(unit, 3 sampler words, 4 border color floats), word count, pixel shader words. The console uploads
each texture through a linear staging surface and `GX2CopySurface` when its tile mode is not
linear aligned.

A tile mode word with bit 8 set describes a texture without data (byte count 0): the mode in bits
0 to 7, a shift in bits 9 to 13 and bits 8 to 10 of the surface's swizzle in bits 16 to 18. Both
sides fill the tiled surface with the byte offset of each element, shifted right, so the result
shows where the GPU looks for each texel. `tex_tiling` uses this for volumes. The other suites tile
and read back with the same code on the host, so they cannot show a wrong address.

Result: `"GX2R"`, version, case count, CRC-32 of the suite file. Each case: status (0 ok, 2 GPU
timeout on the console, 3 host error), width, height, then width * height RGBA words. Each pixel starts as
`0xCDCDCDCD`, so killed or unwritten pixels keep that value.

Version 3 suite: `"GX2S"`, 3, blob count, case count, 32-byte name, then each blob as byte count
and bytes padded to a whole word. Each case: 48-byte name, target width and height (0 for none),
slot count, readback count, the slots (byte size, blob index or `0xFFFFFFFF`, fill word), the
readbacks (slot, byte offset, byte count), divisor count and two divisors, attribute stream count,
fetch shader word count, the streams (8 words of a `GX2AttribStream`), the fetch shader, 57
vertex shader register words (`VertexRegs`), vertex shader word count and words, 41 pixel shader
register words (`PixelRegs41`), pixel shader word count and words, op word count and the ops (see
`OP_*` in `latte.py`). A slot is memory the case owns; ops name slots by index. Cases with
attribute streams get their fetch shader from `GX2InitFetchShaderEx` on the console. The console
records each case's ops into display lists, split at `OP_SYNC`.

The optional first op `OP_TARGET` selects the color format and tile mode. Otherwise the
target is linear RGBA32_UINT. `OP_DEPTH` binds a depth slot. `OP_MSAA` takes separate
color and auxiliary slots, and `OP_RESOLVE` resolves into the tiled target. The console
copies tiled images to a linear surface for readback and resets the context after the
copy. The host reads the corresponding surface through its own layout implementation.
Each pixel still occupies 16 bytes. Formats smaller than 128 bits keep their original
little-endian packed bytes followed by zero padding. Status 3 includes a rejected color
format, so untouched allocation fill cannot pass as rendered data. The GX2 box resolve
can reference internal shader addresses outside the suite. These appear in the replay
notes. The host handles this draw through its dedicated box resolve path.

Version 3 result: `"GX2R"`, 3, case count, suite CRC-32, then the 1024 context registers at
0x28000 as the console's GX2 context state holds them at the start of the suite (word count
first). Each case: status, width, height, the target words, readback byte count and bytes padded
to a whole word, then four word lists, each with its count first: the fetch shader words
`GX2InitFetchShaderEx` made (empty for raw fetch shaders), every command word of the case's
display lists, the word count of each list, and the GPU address of each slot followed by the fetch,
vertex and pixel programs and the target. The host loads the context registers, then replays the
command words list by list through the command processor, with each address field moved to its
host copy of the same object. So a vertex case needs the console result to run on the host.

The fixture interpolates the clip-space position from PARAM0 into integer pixel coordinates in R1,
then fetches each input texture at those coordinates into R2 and R3. The shader body writes R0,
which is exported. Float cases use an RGBA32F target and integer cases RGBA32UI. On hardware,
neither target changes the stored bits. The host sets the same pixel shader registers, but the
renderer reads only the ones it implements (see `canonicalize_ps_regs` in
`runtime/gx2_vk_raster.cpp`).

## Console run

Build the homebrew programs (`tests/homebrew/build.sh OUT`, inside `nix develop ~/flake#wiiu`),
then copy the suites to the SD card and list the ones to run:

```sh
python3 tests/conformance/gen_alu.py SUITES
python3 tests/conformance/gen_tex.py SUITES
python3 tests/conformance/gen_vtx.py SUITES
printf 'alu\nalu_gaps\ntex_format\ntex_filter\ntex_address\ntex_inst\ntex_tiling\ntex_risky\n' > SUITES/run.txt
for f in SUITES/*.suite SUITES/run.txt; do cafe-debug sd put $f /vol/external01/gx2conf/${f##*/}; done
cafe-debug run OUT/gx2_conformance.rpx --until 'GX2CONF DONE' --out LOGS --timeout 600
for s in $(cat SUITES/run.txt); do cafe-debug sd get /vol/external01/gx2conf/$s.result RESULTS/$s.result; done
```

`alu_hang` and `vtx_hang` are left out of the list on purpose. A run with `tex_risky` leaves the
GPU hung, so restart the console before the next launch. The vertex suites run the same way, for
example with `printf 'vtx_format\nvtx_layout\nvtx_index\nvtx_export\nvtx_stream\n'` as the list
and `vtx_risky` alone in a second launch; they take a few seconds in all.

All listed suites run in one launch, which then returns to the menu. Keep console results out of
the repository.

## Host run and report

```sh
make -C tests check-conformance CONFORMANCE_RESULTS=RESULTS \
    CONFORMANCE_DRIVERS="radv=RADV_ICD.json lvp=LVP_ICD.json"
```

The target regenerates the suites, runs every suite that has a console result on each driver with
both shader emitters, and writes `CONFORMANCE_REPORT` (default
`build/recomp/tests/conformance/alu_report.md`) for the ALU suites, `CONFORMANCE_TEX_REPORT`
(default `build/recomp/tests/conformance/tex_report.md`) for the texture suites and
`CONFORMANCE_VTX_REPORT` (default `build/recomp/tests/conformance/vtx_report.md`) for the vertex
suites. The vertex suites replay the command words in `CONFORMANCE_RESULTS`. The target skips
when `CONFORMANCE_RESULTS` has no `.result` files. An empty `CONFORMANCE_DRIVERS` uses the default Vulkan device. Paths must not
contain spaces. The report lists mismatching tuples per case and configuration, sorted into
categories: NaN-vs-NaN mismatches count as NaN payload or NaN sign, never as passes. The texture
report counts lanes that read a channel the format does not store apart (`+Nm`): the console
fills them from another channel where Vulkan returns 0 or 1. The vertex report does the same
for fetched components (`missing component`), names each differing word by vertex, register and
lane, and decodes stream-out queries as the end sample minus the begin sample (the counters run
from power on, so the raw samples never match). Target pixels the console left at the 0xCD fill
and the host at 0 are not counted, only noted: the host starts a new render target cleared instead
of loading the memory under it, so pixels no draw reaches differ by design.

## Comparing renderer revisions

Keep the reference in the matrix layout. Put the exact suite files used for the replay in
`CANDIDATE/inputs`, with each driver's results and notes under
`CANDIDATE/DRIVER/DRIVER-EMITTER`. Run the gate from the repository root.

```sh
python3 tests/conformance/regression_test.py
python3 tests/conformance/regression.py BASE CANDIDATE
```

The gate checks every runnable suite with all eight configurations. Repeat `--config radv_direct`
with other names to select a subset. For an independently confirmed unstable input, pass
`--exclude SUITE:INDEX` with a zero-based index. The gate reports the exclusions.

`regression.csv` records each scored case. A previously matching sample that changes fails the
gate even if another sample improves. A change between two wrong outputs, a newly missing
case output or a new diagnostic also needs review. Missing result or notes files stop the
comparison. Existing unavailable results remain separate.
Like the matrix, this comparison includes untouched background and compares stream queries
by their deltas.

Add `--profiles BEFORE AFTER` to compare two directories produced by `profile_report.py`.
The gate writes `cost-delta.csv` for the suites in AFTER using matching rounds in BEFORE.
Each selected suite needs all the configurations and cache states measured in BEFORE.
It reports medians and ranges for graphics pipeline creation and shaderc. These CPU times
can overlap. Review them alongside GPU measurements and frame captures before drawing
performance conclusions.

## Functional regression gate

Use the same BASE and CANDIDATE layout as above. To run a new binary on a local driver,
choose a fresh candidate directory. Both emitters run. Repeat `--driver` for another local ICD.

```sh
python3 tests/conformance/functional_gate.py BASE CANDIDATE --evidence EVIDENCE \
    --binary build/recomp/tests/gx2_vk_raster_test --driver radv=ICD_JSON --suite tex_inst
python3 tests/conformance/functional_gate.py BASE FULL_REPLAY --evidence EVIDENCE --exclude tex_risky:29
```

The second command scores both emitters on RADV, ANV and Turnip. Repeat `--config` to
specify a different list for an existing replay. Lavapipe has a separate diagnostic
summary and affects the exit status only when no hardware is selected.
Keep the reference, evidence and replay directories separate.
Never include hang suites. An exclusion skips scoring an individual case after its suite runs.

Use a frozen evidence directory from the same tests. Its `ledger.csv` maps `id` to `suite`,
zero-based `index`, `name` and `finding`. The findings `Suite context` and `Variable on GX2`
require review. For each variable case, `variable-words.csv` lists the same `id` and one
zero-based `word_index` per changing word in the concatenated stream readbacks. Other
words remain exact. The stride fixtures also constrain values to possible writers.

Version 2 reports exact observable bits and equivalent outputs separately. Every sample
and channel must pass. Discrete results, including query counts, coverage, depth and
stencil decisions, stay exact. Notes and timing dependence require review. Unavailable
results are blocked. A case must pass on every selected hardware configuration.

The budgets in `functional.py` compare two devices. Vulkan specifies precision for
[individual operations](https://docs.vulkan.org/spec/latest/appendices/spirvenv.html),
[sampling](https://docs.vulkan.org/spec/latest/chapters/textures.html) and
[fixed-point conversion](https://docs.vulkan.org/spec/latest/chapters/fundamentals.html).
Eligible float lanes allow NaN payload differences, subnormal flush to zero and
arithmetic zero signs. Basic operations allow two ULP, special functions eight ULP
or 2^-20 absolute error. Point loads allow two ULP for float, 1/512 for normalized
and 1/128 for compressed or sRGB formats. Filtered samples allow 1/255 absolute
error, or 1/63 for low-bit packed formats. UNORM color exports allow one step per
channel. Integer textures, unrecognized outputs and padding stay exact.

Open `progress.html` for case changes and per-configuration sample counts. `cases.csv`
and `scope.json` retain the rows and selection. A zero exit means no new regression
signals, even if the baseline contains failures. Status changes, new notes and loss
of a functional pass require review. Lost exact samples and changed misses remain
visible and require review when the candidate fails the functional comparison.
Invalid or incomplete inputs stop the run.

## Arithmetic consumer tests

Start with an arithmetic gate directory containing `cases.csv` and the four ALU suites
in `inputs`, including both holdouts. Keep the console reference and all eight Vulkan
configurations from that gate. Generate into a fresh directory.

```sh
python3 tests/conformance/gen_downstream.py GATE RUN/console
```

The generator reconstructs and checks the original suite bytes. The `use_` suites cover
operations with a mismatch on any configuration and float identity controls. The
`check_` suites cover the other RGBA32F draws, since equal raw exports can hide a
difference in a shader that consumes the result before export. Each group starts
with the original shader. The other draws append Latte instructions before export.
The programs run independently on GX2 and Vulkan with identical inputs.

- Color and depth clamp to the unit interval, scale to 8 or 24 bits and round to
  nearest even. Screen maps [-1, 1] to a 1920-unit grid with the same rounding.
- Positive and alpha compare against zero (strictly greater) and one half (inclusive).
- Lighting scales a clamped value by 0.75 and adds 0.125 before color conversion.
  Feedback adds 1/256 sixteen times to a clamped value before color conversion.
- Integer reciprocals expose the low byte and upper 16 bits. Their raw results
  must still match, as must mixed integer and sentinel lanes.

Use the console procedure above with the generated `run.txt`. Save the first results in
`RUN/console` and repeat in reverse suite order into `RUN/repeat` with the same filenames.
Replay each driver with both emitters, then score the captures.

```sh
python3 tests/conformance/run_host.py BINARY RUN/console RUN/radv --driver radv=ICD_JSON
python3 tests/conformance/downstream.py GATE RUN REPORT
```

For a later build, reuse the same suites and console captures. Supply the new arithmetic
gate as GATE and add `--selection ORIGINAL_GATE` to keep the original cohort. Check the
ordinary gate for new failures outside that cohort. The scorer verifies repeated console
bytes, the original raw results on every device and the identity controls. It writes
`consumers.csv` with per-configuration word counts and the first differing word, and
`cases.csv` with one verdict per source case including controls. A mismatch, diagnostic
or invalid capture returns nonzero. The `same_raw_differences` column counts downstream
differences where the separate raw draw matched in that lane. A standalone export
can hide an intermediate difference. These counts do not assign a cause.

“Matches tested consumers” requires exact results for every selected downstream draw
on every configuration. The raw gate stays separate. These are shader computations.
They do not establish what happens in fixed-function depth testing, triangle coverage,
other shader paths or a particular game.

## Depth-buffer consumer tests

Use a frozen downstream replay and its scored cases. These tests select cases whose
only failing profile was `depth24`. For each case they take the union of lanes whose
depth code differed on any driver or emitter. The generator supports the unary float
operations listed in `gen_depth_use.py` and the masked PVPS fixture.

```sh
python3 tests/conformance/gen_depth_use.py RUN REPORT/cases.csv DEPTH/console
```

Run the generated suites on GX2, then repeat in reverse suite order into `DEPTH/repeat`.
Use matching filenames. Replay the same version 3 suites with the first console
capture for command data. Repeat the host command for each of the four drivers.

```sh
python3 tests/conformance/run_host.py BINARY DEPTH/console DEPTH/radv --console DEPTH/console --driver radv=ICD_JSON
python3 tests/conformance/check_depth_use.py RUN REPORT/cases.csv DEPTH RESULTS
```

Each pixel starts black with depth written unconditionally. A second point runs the
source ALU in a vertex shader on the original operand tuple and exports the selected
lane as clamped position Z. White means this point passed. Each draw uses either
D24S8 or D32F with less or less-or-equal. Known depths check the comparisons and
channel selection. Always and never check coverage. Repeated padding must agree and
does not contribute to the counts.

The seed is the original GX2 raw float at offsets 0, ±1 and ±16 units of 1/(2^24-1).
Add `--intermediate` to both generator and scorer with fresh directories to test
±2, ±4 and ±8. The unit is the same on both formats. It is not a D32F ULP.
The report separates ties, clamped ties and gaps shortened by clipping from full
requested gaps. The offset describes the seed relative to the original console value,
before the depth attachment stores it.

`depth.csv` counts tested pixels and changes in either direction. `differences.csv`
records each changed winner with its original zero-based word index (four words per
tuple). A changed winner, failed control, unstable reference or diagnostic returns
nonzero. The test deliberately stresses near ties. It cannot estimate the frequency
of visible differences in games.

## Texture consumer tests

Use a frozen full gate with original and holdout texture inputs and all eight
configurations. Generate a fresh set of fixtures for floating-point texture
mismatches. Existing review-only cases remain outside the new score.

```sh
python3 tests/conformance/gen_texture_use.py GATE RUN/console
```

Capture the generated suites twice on GX2, keeping risky cases last on both passes.
Put the second results in `RUN/repeat`. Run both emitters on each driver with the
same generated suites, then check the results.

```sh
python3 tests/conformance/run_host.py BINARY RUN/console RUN/radv --driver radv=ICD_JSON
python3 tests/conformance/check_texture_use.py GATE RUN REPORT
```

Each group replays the original shader and appends two independent uses of its
result. The first packs 8-bit color, a shader blend over 50% gray using clamped
source alpha, and the decisions x > 0 and x >= 0.5 into each output word.
The second uses the original result as coordinates for two parallel nearest-filtered
lookups into a 256 by 256 ramp. One reads clamped RG, the other clamped BA.
The ramp encodes the selected texel in RG.
This tests shader computations, not fixed-function blending or game visibility.

`details.csv` counts changed channels per configuration. Alpha is the fourth-lane
subset of the half-threshold check. `cases.csv` summarizes each case across all
configurations. Only cases with finite raw differences at most 1/255, identical
consumer outputs, unchanged raw controls and no diagnostics count as matching these
uses. A difference of one output code remains a difference. The original gate
is unaffected. Missing data, failed controls or any unresolved case return nonzero.

## Diagnose differences offline

Run `python3 tests/conformance/discrepancies.py MATRIX.sqlite NEW.csv` with Python and NumPy.
The input is the full database produced by `matrix.py`. Repeat `--exclude SUITE:INDEX`
for independently established unstable references. The output has a row per case and
configuration including the first differing input, raw outputs and number of differing
samples. Run `python3 tests/conformance/discrepancies_test.py` for synthetic checks.

The float columns count changed lanes. Fill patterns are counted separately because an
untouched target can resemble a finite value. NaN pairs include quiet-bit-only changes.
Finite values include signed zero, adjacent floats and larger gaps. The UNORM8 diagnostic
models clamping to [0, 1] and rounding to nearest even. The reciprocal column counts pairs
consistent with dividing an 8-bit code by 255 versus multiplying by a rounded float32
reciprocal. The comparison at 0.5 is a hypothetical branch. Neither models actual shader
usage or sets a pass threshold. Packed RGBA8 and sRGB use byte differences. Other raw
words and stream queries retain their recorded representation. Blank metrics do not apply.
