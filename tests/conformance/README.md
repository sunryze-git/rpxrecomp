# Latte conformance suites

Bit-exact checks of the Latte shader path against a real console. A case is R700 shader
microcode, its register state and its inputs. Its result is the raw render target and, for vertex
cases, the memory the GPU wrote. The same suite file runs on the console through
`tests/homebrew/gx2_conformance.rpx` and on the host through the `conformance` mode of
`gx2_vk_raster_test`. `compare.py`, `compare_tex.py` and `compare_vtx.py` diff the two.

ALU suites use file version 1, texture and sampler suites version 2, and vertex fetch,
stream-out and raster suites version 3.

## Files

- `latte.py`: R700 ALU and CF assembler, pixel fixture, suite and result file formats.
- `gen_alu.py OUT`: writes `alu`, `alu_gaps` and `alu_hang` suites with a `.json` manifest each.
- `gen_tex.py OUT`: writes the `tex_format`, `tex_filter`, `tex_address`, `tex_inst` and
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
printf 'alu\nalu_gaps\ntex_format\ntex_filter\ntex_address\ntex_inst\ntex_risky\n' > SUITES/run.txt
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
