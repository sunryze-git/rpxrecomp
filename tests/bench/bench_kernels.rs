//! Recompiles the PowerPC kernels of cpu_bench, or with --time measures how long recompiling takes.

use rpxrecomp::cemu_patch::Patch;
use rpxrecomp::rpx::Rpx;
use rpxrecomp::{emit, emit_llvm};
use std::collections::hash_map::DefaultHasher;
use std::fmt::Write as _;
use std::hash::{Hash, Hasher};
use std::time::Instant;
use std::{env, fs};

const BASE: u32 = 0x0200_0000;
const SIZE: u32 = 0x800;
const BLR: u32 = 0x4E80_0020;

const KERNELS: [(&str, u32); 4] = [
    ("int_alu", 0),
    ("paired_single", 0x100),
    ("branch_dispatch", 0x200),
    ("atomic_sync", 0x300),
];
/// The functions that branch_dispatch calls through the table.
const HANDLERS: [u32; 4] = [0x400, 0x420, 0x440, 0x460];
const TABLE: u32 = 0x480;

/// Every kernel takes its loop count in r3 and returns a result in r3. The instructions the patch assembler lacks
/// are written as words.
const SOURCE: &str = "[kernels]
moduleMatches=0

# r4: a seed
.origin = 0x02000000
mtctr r3
li r6, 0
_alu_loop:
slwi r7, r4, 13
xor r4, r4, r7
srwi r7, r4, 17
xor r4, r4, r7
slwi r7, r4, 5
xor r4, r4, r7
mullw r8, r4, r4
add r6, r6, r8
rlwinm r6, r6, 7, 0, 31
subf r6, r4, r6
bdnz _alu_loop
mr r3, r6
blr

# r4: 64 pairs of singles, r5: where 64 results go, f1: the first sum, f2 and f3: factors
.origin = 0x02000100
mtctr r3
li r7, 0
_ps_loop:
add r8, r4, r7
add r9, r5, r7
.int 0xE0880000 # psq_l f4, 0(r8), 0, qr0
.int 0x102120BA # ps_madd f1, f1, f2, f4
.int 0x10A100F2 # ps_mul f5, f1, f3
.int 0xE0C90000 # psq_l f6, 0(r9), 0, qr0
.int 0x10A5302A # ps_add f5, f5, f6
.int 0xF0A90000 # psq_st f5, 0(r9), 0, qr0
addi r7, r7, 8
rlwinm r7, r7, 0, 23, 28
bdnz _ps_loop
li r3, 0
blr

# r4: 256 operations of a byte each
.origin = 0x02000200
mflr r0
stw r0, 4(r1)
stwu r1, -32(r1)
stw r30, 8(r1)
stw r31, 12(r1)
mr r31, r3
mr r30, r4
li r6, 0
li r9, 0
lis r10, 0x0200
ori r10, r10, 0x0480
_op_loop:
lbzx r7, r30, r9
cmpwi r7, 1
blt _op0
beq _op1
cmpwi r7, 3
blt _op2
beq _op3
slwi r8, r7, 2
lwzx r8, r10, r8
mtctr r8
bctrl
b _op_next
_op0:
addi r6, r6, 3
b _op_next
_op1:
xori r6, r6, 0x1234
b _op_next
_op2:
mulli r6, r6, 5
b _op_next
_op3:
rlwinm r6, r6, 9, 0, 31
_op_next:
addi r9, r9, 1
clrlwi r9, r9, 24
subi r31, r31, 1
cmpwi r31, 0
bne _op_loop
mr r3, r6
lwz r30, 8(r1)
lwz r31, 12(r1)
addi r1, r1, 32
lwz r0, 4(r1)
mtlr r0
blr

# r4: a counter, r5: a word to publish it in
.origin = 0x02000300
mtctr r3
_atomic_loop:
.int 0x7CC02028 # lwarx r6, 0, r4
addi r6, r6, 1
.int 0x7CC0212D # stwcx. r6, 0, r4
bne- _atomic_loop
.int 0x7C0004AC # sync
stw r6, 0(r5)
bdnz _atomic_loop
lwz r3, 0(r5)
blr

.origin = 0x02000400
addi r6, r6, 17
blr
.origin = 0x02000420
xori r6, r6, 0x5A5A
blr
.origin = 0x02000440
neg r6, r6
blr
.origin = 0x02000460
srwi r11, r6, 3
xor r6, r6, r11
blr

# Indexed by operation. The first four are done in line.
.origin = 0x02000480
.int 0, 0, 0, 0
.int 0x02000400, 0x02000420, 0x02000440, 0x02000460
";

fn assemble() -> Vec<u32> {
    let mut modules = [(
        "kernels".into(),
        Rpx::from_code(BASE, BASE, &[BLR; SIZE as usize / 4]),
    )];
    Patch::parse("kernels", SOURCE, &Default::default())
        .and_then(|patch| patch.apply(&mut modules))
        .expect("assemble the kernels");
    let words = modules[0].1.sections[0].data.chunks_exact(4);
    words
        .map(|word| u32::from_be_bytes(word.try_into().unwrap()))
        .collect()
}

/// `copies` of the kernels one after the other. Calls through the table stay with the first copy.
fn program(words: &[u32], copies: u32) -> Rpx {
    let mut rpx = Rpx::from_code(BASE, BASE, &words.repeat(copies as usize));
    for copy in 0..copies {
        let offsets = KERNELS.iter().map(|kernel| kernel.1).chain(HANDLERS);
        rpx.functions
            .extend(offsets.map(|offset| BASE + copy * SIZE + offset));
    }
    rpx
}

fn generate(c_file: &str, ir_file: Option<&str>) {
    let words = assemble();
    let mut ir = ir_file.map(|_| emit_llvm::header(false));
    let (entries, code, lowered) = emit::emit_mixed(&program(&words, 1), ir.as_mut());
    let mut out = String::from("#include \"cpu_bundle.h\"\n");
    if ir.is_some() {
        out.push_str("#include \"llvm_bridge.h\"\n");
    }
    for entry in &entries {
        writeln!(out, "void fn_{entry:08X}(PPCContext *c);").unwrap();
    }
    out.push_str(&code);
    writeln!(out, "static ppc_func_t *functions[{}] = {{", SIZE / 4).unwrap();
    for entry in &entries {
        writeln!(out, "[{}] = fn_{entry:08X},", (entry - BASE) / 4).unwrap();
    }
    writeln!(out, "}};\nppc_func_t **ppc_code_table = functions;").unwrap();
    writeln!(
        out,
        "uint32_t ppc_code_base = {BASE:#x}, ppc_code_size = {SIZE:#x};"
    )
    .unwrap();
    let backend = if ir.is_some() { "llvm" } else { "c" };
    out.push_str("#define SHOWN __attribute__((visibility(\"default\")))\n");
    writeln!(out, "SHOWN const char bench_backend[] = \"{backend}\";").unwrap();
    writeln!(
        out,
        "SHOWN const uint32_t bench_image_base = {BASE:#x}, bench_image[{}] = {{",
        SIZE / 4
    )
    .unwrap();
    for word in &words {
        write!(out, "{word:#x},").unwrap();
    }
    out.push_str("};\n");
    for (name, offset) in KERNELS {
        writeln!(
            out,
            "SHOWN void bench_{name}(PPCContext *c) {{ fn_{:08X}(c); }}",
            BASE + offset
        )
        .unwrap();
    }
    // The LLVM backend leaves functions with some instructions to C.
    let own: Vec<_> = KERNELS
        .iter()
        .map(|kernel| ir.is_none() || lowered.contains(&(BASE + kernel.1)))
        .collect();
    writeln!(
        out,
        "SHOWN const _Bool bench_own[] = {{{}}};",
        own.iter().map(|own| format!("{own},")).collect::<String>()
    )
    .unwrap();
    fs::write(c_file, out).expect("write the C code");
    if let (Some(file), Some(ir)) = (ir_file, ir) {
        fs::write(file, ir).expect("write the LLVM code");
    }
}

fn time(quick: bool) {
    const COPIES: u32 = 64;
    let words = assemble();
    let rpx = program(&words, COPIES);
    let code = &words[..TABLE as usize / 4];
    let instructions = f64::from(COPIES) * code.iter().filter(|&&word| word != BLR).count() as f64;
    let functions = COPIES as usize * (KERNELS.len() + HANDLERS.len());
    for llvm in [false, true] {
        let mut samples = Vec::new();
        let mut outputs = Vec::new();
        for n in 0..if quick { 4 } else { 21 } {
            let mut ir = String::new();
            let start = Instant::now();
            let (entries, code, lowered) = emit::emit_mixed(&rpx, llvm.then_some(&mut ir));
            let elapsed = start.elapsed().as_nanos() as f64;
            let mut hash = DefaultHasher::new();
            (&code, &ir).hash(&mut hash);
            outputs.push((entries.len(), lowered.len(), hash.finish()));
            // The first pass warms up.
            if n > 0 {
                samples.push(format!("{:.3}", elapsed / instructions));
            }
        }
        // The hash and the functions left to C change with the recompiler, so only the passes are compared.
        let repeatable =
            outputs.iter().all(|output| *output == outputs[0]) && (outputs[0].1 > 0) == llvm;
        let check = format!("functions={} repeatable={repeatable}", outputs[0].0);
        let expected = format!("functions={functions} repeatable=true");
        println!(
            "{{\"name\":\"cpu.recompile_{}\",\"operation\":\"PowerPC instruction\",\"valid\":{},\"check\":\"{check}\",\
             \"expected\":\"{expected}\",\"samples\":[{}]}}",
            if llvm { "llvm" } else { "c" },
            check == expected,
            samples.join(",")
        );
    }
}

fn main() {
    let args: Vec<String> = env::args().skip(1).collect();
    match args.iter().map(String::as_str).collect::<Vec<_>>()[..] {
        ["--time"] => time(false),
        ["--time", "--quick"] => time(true),
        [c_file] => generate(c_file, None),
        [c_file, ir_file] => generate(c_file, Some(ir_file)),
        _ => panic!("usage: bench_kernels --time [--quick] | OUT.c [OUT.ll]"),
    }
}
