use super::*;
use crate::emit::tests::Image;
use crate::rpx::Rpx;
use crate::tests::{run_ir, run_ir_at};
use std::process::Command;

// The middle function only calls the inner function. The latter reads
// r3 and conditionally overwrites r4. Neither may touch the caller's r7.
const NESTED: &[u32] = &[
    0x38630001, 0x38800011, 0x38e00021, 0x48000011, 0x39040001, 0x39270001, 0x4e800020, 0x48000009,
    0x4e800020, 0x2c030000, 0x41820008, 0x38800009, 0x38a00003, 0x4e800020,
];

#[test]
fn recursive_call_effects() {
    // Two mutually recursive functions. Each reads and writes a different
    // GPR before its call. A third caller must see both sets of effects.
    let image = Image::new(
        0x13000,
        &[
            0x48000009, 0x4e800020, 0x38630001, 0x48000009, 0x4e800020, 0x38840001, 0x4bfffff1,
            0x4e800020,
        ],
    );
    let chunk = image.polling().chunk(&[]);
    let direct = Chunk::direct_entries(&[chunk]);
    for target in [0x13008, 0x13014] {
        let sig = &direct.sigs[&target];
        let e = sig.effects;
        assert_eq!(e.inputs & 0xffff_ffff, slot(12) | slot(16));
        assert_eq!(e.clobbers, slot(12) | slot(16) | slot(640));
        assert_eq!(sig.in_regs, vec![12, 16]);
        assert_eq!(sig.out_regs, vec![12, 16]);
    }
}

#[test]
fn cross_chunk_liveness() {
    let split = |image: Image, omit: u32| -> Vec<Chunk> {
        let mut chunks = Vec::new();
        for (entry, body) in image.polling().bodies() {
            if entry != omit {
                chunks.push(Chunk::default());
                chunks.last_mut().unwrap().add(entry, body);
            }
        }
        chunks
    };
    let mut chunks = split(Image::new(0x11000, NESTED), 0);
    assert_eq!(chunks.len(), 3);
    let resolved = Chunk::direct_entries(&chunks);
    let middle = &resolved.sigs[&0x1101c];
    assert_ne!(middle.effects.inputs & slot(12), 0);
    assert_ne!(middle.effects.inputs & slot(16), 0);
    assert_ne!(middle.effects.clobbers & slot(16), 0);
    assert_eq!(
        (middle.effects.inputs | middle.effects.clobbers) & slot(28),
        0
    );
    assert_eq!(middle.in_regs, vec![12, 16, 20]);
    assert_eq!(middle.out_regs, vec![16]);
    // Nothing is known of a function that another module or a hook defines.
    let unknown = Chunk::direct_entries(&chunks[..2]);
    assert!(unknown.sigs[&0x1101c].effects == Effects::ALL);
    let text = chunks.remove(0).finish(&resolved);
    let (before, after) = text.split_once("call fastcc i32 @direct_0001101C").unwrap();
    // r4 (%p16) is passed and returned in registers: only its entry load touches %p16 before the call.
    assert_eq!(before.matches(", ptr %p16\n").count(), 1);
    assert_eq!(before.matches(", ptr %p28\n").count(), 1);
    assert_eq!(text.matches("load i32, ptr %p28\n").count(), 1);
    assert!(after.contains(", ptr %p28\n"));
    // Verify callee-side flushing when a register-passed input reaches an unknown function.
    let image = Image::new(
        0x14000,
        &[
            0x3860002a, // li r3, 42
            0x48000009, // bl 0x1400c
            0x4e800020, // blr
            0x38830001, // addi r4, r3, 1 (reads r3 locally, does not write r3)
            0x48000009, // bl 0x14018 (omitted)
            0x4e800020, // blr
            0x4e800421, // 0x14018: bctrl
            0x4e800020,
        ],
    );
    let mut chunks = split(image, 0x14018);
    let direct = Chunk::direct_entries(&chunks);
    // 0x1400c reads r3 locally, so r3 is passed in a register even so.
    assert!(direct.sigs[&0x1400c].in_regs.contains(&12));
    let callee_ir = chunks.remove(1).finish(&direct);
    let (before, _) = callee_ir.split_once("call void @fn_00014018").unwrap();
    // r3 was never written locally, yet must be flushed to %p12 before the call.
    assert!(before.contains("store i32") && before.contains(", ptr %p12\n"));
}

/// A block below the entry leaves nothing dirty behind it, but the entry itself still holds
/// the arguments its caller passed in registers.
#[test]
fn entry_above_other_blocks_flushes_register_arguments() {
    let words = [
        0x3860_002a, // 0x15000: li r3, 42
        0x4800_0011, // bl 0x15014
        0x4e80_0020, // blr
        0x4800_001d, // 0x1500c: bl 0x15028
        0x4e80_0020, // blr
        0x3883_0001, // 0x15014: addi r4, r3, 1
        0x4800_0011, // bl 0x15028
        0x2c03_0000, // cmpwi r3, 0
        0x4182_ffec, // beq 0x1500c
        0x4e80_0020, // blr
        0x4e80_0421, // 0x15028: bctrl (omitted)
        0x4e80_0020, // blr
    ];
    let image = Image::new(0x15000, &words).polling();
    let program = Program::analyze(&image.rpx, &Default::default());
    let f = program
        .functions
        .iter()
        .find(|f| f.entry == 0x15014)
        .unwrap();
    assert_eq!(f.body.first(), Some(&0x1500c));
    assert!(!f.labels.contains(&f.entry));
    let chunk = image.chunk(&[0x15028]);
    let direct = Chunk::direct_entries(std::slice::from_ref(&chunk));
    assert!(direct.sigs[&0x15014].in_regs.contains(&12));
    let text = chunk.finish(&direct);
    let (_, body) = text.split_once("@direct_00015014(ptr noalias %c").unwrap();
    let (_, entry) = body.split_once(&format!("\nL{}:\n", 0x15014)).unwrap();
    let (before_call, _) = entry.split_once("call void @fn_00015028").unwrap();
    assert!(
        before_call.contains(", ptr %p12\n"),
        "r3 not stored:\n{before_call}"
    );
}

#[test]
fn switches_and_indirect_jumps_lower_to_llvm() {
    // GHS-style inline jump table with the cases 0x1020 and 0x1024.
    let sw_words = [
        0x2803_0001, // 0x1000: cmplwi r3, 1
        0x4181_0020, // 0x1004: bgt 0x1024
        0x3C00_0000, // 0x1008: lis r0, 0x1020@ha
        0x5463_103A, // 0x100c: slwi r3, r3, 2
        0x3000_1020, // 0x1010: addic r0, r0, 0x1020@l
        0x7C03_0214, // 0x1014: add r0, r3, r0
        0x7C09_03A6, // 0x1018: mtctr r0
        ppc::BCTR,   // 0x101c: bctr
        0x4800_0008, // 0x1020: b 0x1028
        0x4800_0004, // 0x1024: b 0x1028
        0x4E80_0020, // 0x1028: blr
    ];
    let mut rpx = Rpx::from_code(0x1000, 0x1000, &sw_words);
    rpx.code_pointers.push(0x1020);
    let program = Program::analyze(&rpx, &Default::default());
    assert_eq!(program.switches[&0x101c], [0x1020, 0x1024]);
    let image = Image::from(rpx).polling();
    assert!(!image.bodies()[0].1.builder.tail);
    let text = image.code();
    assert!(text.contains("switch i32 "));
    assert!(text.contains("i32 4128, label %L4128"));
    assert!(text.contains("i32 4132, label %L4132"));
    assert!(text.contains("call ptr @ir_lookup(i32 "));

    // Non-switch bctr tail thunk: mtctr r3; bctr
    let image = Image::new(0x2000, &[0x7c6903a6, ppc::BCTR]).polling();
    let chunk = image.chunk(&[]);
    assert!(chunk.bodies[&0x2000].builder.tail);
    let direct = Chunk::direct_entries(std::slice::from_ref(&chunk));
    assert!(!direct.sigs.contains_key(&0x2000));
    assert!(chunk.finish(&direct).contains("musttail call void "));
}

fn x_form(op: u32, d: u32, a: u32, b: u32, xo: u32) -> u32 {
    op << 26 | d << 21 | a << 16 | b << 11 | xo << 1
}
const LOGIC: [u32; 4] = [124, 284, 412, 476]; // nor, eqv, orc, nand
const CARRY: [u32; 8] = [8, 10, 136, 138, 200, 202, 232, 234];
const CR_LOGIC: [u32; 8] = [33, 129, 193, 225, 257, 289, 417, 449];
// lhax, lhaux, lwbrx, lhbrx, stwbrx, sthbrx
const INDEXED: [u32; 6] = [343, 375, 534, 790, 662, 918];

/// mtspr or mfspr of `spr` (XO 467 or 339), and mftb (XO 371).
fn spr_form(d: u32, spr: u32, xo: u32) -> u32 {
    x_form(31, d, spr & 31, spr >> 5, xo)
}

#[test]
fn an_unsupported_instruction_stops_the_program_only_when_it_runs() {
    let mtmsr = 0x7c600124;
    assert!(!supports(0) && !supports(mtmsr) && supports(0x38600001));
    // cmpwi r3, 0; beq 0x100c; mtmsr r3; li r3, 5; blr
    let words = [0x2c030000, 0x41820008, mtmsr, 0x38600005, 0x4e800020];
    let image = Image::new(0x1000, &words);
    assert_eq!(image.bodies()[0].1.unsupported(), [mtmsr]);
    image.run(
        "extern \"C\" void ppc_unsupported(PPCContext *c, uint32_t addr, uint32_t word) {
            exit(addr != 0x1008 || word != 0x7c600124 || c->r[3] != 1);
        }
        int main() {
            PPCContext c = {};
            fn_00001000(&c);
            if (c.r[3] != 5) return 2;
            c.r[3] = 1;
            fn_00001000(&c);
            return 3;
        }",
    );
}

#[test]
fn an_unsupported_instruction_sees_the_registers_written_before_it() {
    // fmr f1, f2, and a form of opcode 63 that names f1 as its target
    Image::new(0x1000, &[0xfc20_1090, 0xfc20_0002, 0x4e80_0020]).run(
        "extern \"C\" void ppc_unsupported(PPCContext *c, uint32_t, uint32_t) { exit(c->f[1] != 2); }
        int main() {
            PPCContext c = {};
            c.f[1] = 1, c.f[2] = 2;
            fn_00001000(&c);
            return 3;
        }",
    );
}

#[test]
fn user_monitor_registers_read_zero_or_the_gather_pipe() {
    // mfspr r4, 0x388 (LCGetDMAQueueLength); mfspr r5, 0x3a9 (OSSaveContext); mfspr r6, 0x3a9 + 4
    let words = [0x7c88e2a6, 0x7ca9e2a6, 0x7ccdeaa6, 0x4e800020];
    let ir = header(true) + &Image::new(0x1000, &words).code();
    run_ir(
        &ir,
        "int main() {
            PPCContext c = {};
            c.core = 2;
            c.r[4] = c.r[5] = c.r[6] = 9;
            ppc_gather_pipes[2].overflow = true;
            fn_00001000(&c);
            return c.r[4] || c.r[5] != 2 || c.r[6];
        }",
    );
}

#[test]
fn function_that_saves_cr_keeps_register_arguments() {
    let words = [
        0x48000009, // bl 0x1008
        0x4e800020, // blr
        0x9421fff0, // stwu r1, -16(r1)
        0x7d800026, // mfcr r12
        0x91810008, // stw r12, 8(r1)
        0x7c843014, // addc r4, r4, r6
        0x7c632914, // adde r3, r3, r5
        0x7c6318f8, // not r3, r3
        0x2d030000, // cmpwi cr2, r3, 0
        0x40880008, // bge cr2, 0x102c
        0x7c8420f8, // not r4, r4
        0x60000000, // nop
        0x81810008, // lwz r12, 8(r1)
        0x7d820120, // mtcrf 0x20, r12
        0x38210010, // addi r1, r1, 16
        0x4e800020, // blr
    ];
    let chunk = Image::new(0x1000, &words).polling().chunk(&[]);
    let direct = Chunk::direct_entries(std::slice::from_ref(&chunk));
    let sig = &direct.sigs[&0x1008];
    assert!(sig.in_regs.starts_with(&[12, 16, 20, 24]) && sig.out_regs == [12, 16]);
    assert!(
        chunk
            .finish(&direct)
            .contains("call fastcc {i32,i32} @direct_00001008(")
    );
}

#[test]
fn small_functions_are_inlined_into_callers_in_other_files() {
    let words = [
        0x4800000d, // bl 0x100c
        0x48000011, // bl 0x1014
        0x4e800020, // blr
        0xfc21102a, // fadd f1, f1, f2
        0x4e800020, // blr
        0x38a30007, // addi r5, r3, 7
        0x4e800020, // blr
    ];
    let chunks: Vec<Chunk> = Image::new(0x1000, &words)
        .bodies()
        .into_iter()
        .map(|(entry, body)| {
            let mut chunk = Chunk::default();
            chunk.add(entry, body);
            chunk
        })
        .collect();
    let direct = Chunk::direct_entries(&chunks);
    let caller = chunks[0].finish(&direct);
    assert!(caller.contains("define available_externally hidden fastcc double @direct_0000100C("));
    assert!(caller.contains("define hidden void @fn_00001000(ptr noalias %c) strictfp {"));
    // r5 is returned through the context.
    assert!(caller.contains("declare hidden fastcc void @direct_00001014("));

    let scratch = crate::title::Staging::new(&std::env::temp_dir().join("inline")).unwrap();
    let file = scratch.path.join("caller.ll");
    std::fs::write(&file, header(false) + &caller).unwrap();
    let out = Command::new("clang")
        .args(["-O2", "-Wno-override-module", "-S", "-emit-llvm", "-o", "-"])
        .arg(&file)
        .output()
        .unwrap();
    assert!(
        out.status.success(),
        "{}",
        String::from_utf8_lossy(&out.stderr)
    );
    let optimized = String::from_utf8(out.stdout).unwrap();
    assert!(!optimized.contains("@direct_0000100C("), "{optimized}");
    assert!(optimized.contains("@direct_00001014("), "{optimized}");
}

/// Barriers must reach the machine code, on x86-64 and on ARM64.
#[test]
fn guest_barriers_reach_the_machine_code() {
    let scratch = crate::title::Staging::new(&std::env::temp_dir().join("barriers")).unwrap();
    let assembly = |target: &str, source: &str| {
        let file = scratch.path.join("source");
        std::fs::write(&file, source).unwrap();
        let out = Command::new("clang")
            .args([
                target,
                "-O2",
                "-Wno-override-module",
                "-S",
                "-o",
                "-",
                "-x",
                "ir",
            ])
            .arg(&file)
            .output()
            .unwrap();
        assert!(
            out.status.success(),
            "{}",
            String::from_utf8_lossy(&out.stderr)
        );
        String::from_utf8(out.stdout).unwrap()
    };
    const ARM: &str = "--target=aarch64-linux-gnu";
    const X86: &str = "--target=x86_64-linux-gnu";
    let (sync, eieio, isync) = (0x7c0004ac, 0x7c0006ac, 0x4c00012c);
    let code = |word| {
        let mut ir = header(true);
        add_function(&mut ir, 0x1000, &[word, 0x4e800020]);
        ir
    };
    let arm = |word| function(&assembly(ARM, &code(word)), "fn_00001000").to_string();
    assert!(arm(isync).contains("dmb\tishld\n"));
    for word in [sync, eieio] {
        assert!(arm(word).contains("dmb\tish\n"));
        let x86 = assembly(X86, &code(word));
        let x86 = function(&x86, "fn_00001000");
        assert!(x86.contains("mfence") || x86.contains("lock"), "{x86}");
    }
}

/// The functions that tests/ir_edges_test.cpp calls.
fn edges() -> String {
    let mut ir = header(true);
    let blr = 0x4e800020;
    for (entry, words) in [
        (0x1000, vec![0x90830004, 0x80a30004, blr]),
        (0x2000, vec![0x38630001, 0x4200fffc, blr]),
        (0x3000, vec![0x48000009, blr, 0x38630007, blr]),
        (0x4000, vec![0x4e800421, blr]),
        // fctiw f1, f2
        (0x17000, vec![0xfc20101c, blr]),
        // A call of fadd f1, f1, f2, which is inlined.
        (0x18000, vec![0x48000009, blr, 0xfc21102a, blr]),
        // Both sides of the diamond feed a call.
        (
            0x5000,
            vec![
                0x2c030000, 0x4182000c, 0x38630002, 0x4800000c, 0x38600005, 0x48000004, 0x48000009,
                blr, 0x38a30007, 0x38c50001, blr,
            ],
        ),
        // Skip unreachable words before a tail transfer to an import.
        (0x6000, vec![0x4800000c, 0, 0, 0x48000000]),
        // Seven words exercise one vector and three scalar lanes.
        (0x7000, vec![0xbf230000, 0x4e800020]),
        (0x8000, vec![0xbb230000, 0x4e800020]),
        // psq_st f2, 0(r3) with both lanes and GQR0.
        (0x9000, vec![0xf0430000, blr]),
        // lfs, raw stfs, frsp, stfs, stfd. Preserve both lanes across raw observations.
        (
            0xb000,
            vec![
                0xc0230000, 0xd0230004, 0xfc400818, 0xd0430008, 0xd8230010, blr,
            ],
        ),
        // stwu r1,-16(r1) followed by two frame-relative stores.
        (0xc000, vec![0x9421fff0, 0x90810010, 0x90a10014, blr]),
        // A branch skips the single result on one path.
        (0xd000, vec![0x48000009, blr, 0x41820008, 0xec22182a, blr]),
        (
            0xe000,
            vec![0x90830000, 0x90a30004, 0x38630008, 0x90830000, blr],
        ),
        // A temporary lfs consumed exclusively by arithmetic.
        (0xf000, vec![0xc0230000, 0xec21182a, 0xd0230004, blr]),
        // ps_sel, fsel, ps_sum0 and ps_sum1 with overlapping operands.
        (
            0x10000,
            vec![0x102208ee, 0xfc8220ee, 0x10a53154, 0x10e739d6, blr],
        ),
        // Store, overwrite and reload the same pair and GPR range.
        (
            0x12000,
            vec![
                0x38e00021, 0xc0430000, 0xf0430008, 0xc0430004, 0xe0430008, 0x3be0002a, 0xbfe30010,
                0x3be00000, 0xbbe30010, 0x393f0001, blr,
            ],
        ),
        // stb, sth, stw and stfd through r3, then the matching loads.
        (
            0x13000,
            vec![
                0x98830000, 0xb0830002, 0x90830004, 0xd8430008, 0x88a30000, 0xa0c30002, 0x80e30004,
                0xc8630008, blr,
            ],
        ),
        // The same stores through r1.
        (
            0x14000,
            vec![0x98810000, 0xb0810002, 0x90810004, 0xd8410008, blr],
        ),
        // stbu r4, sthu r4 and stfdu f2, each to -16(r1).
        (0x16000, vec![0x9c81fff0, 0xb481fff0, 0xdc41fff0, blr]),
        // cmpwi r3, 0; r4 = 1, 2 or 3 for less, equal or greater; r5 = 1 if bso.
        (
            0x15000,
            vec![
                0x2c030000, 0x38800001, 0x41800010, 0x38800002, 0x41820008, 0x38800003, 0x38a00001,
                0x41830008, 0x38a00000, blr,
            ],
        ),
    ] {
        let mut rpx = Rpx::from_code(entry, entry, &words);
        if entry == 0x6000 {
            rpx.import_branches.insert(0x600c, 0);
        }
        let mut bodies = Image::from(rpx).polling().bodies();
        let body = bodies.remove(0).1;
        if entry == 0xf000 {
            assert!(!body.builder.code.contains("@widen(") && !body.builder.code.contains("@cut("));
        }
        if entry == 0x2000 {
            assert!(!body.builder.code.contains("~{memory}"));
            assert!(body.builder.code.contains("load atomic"));
        }
        let mut chunk = Chunk::default();
        chunk.add(entry, body);
        for (entry, body) in bodies {
            chunk.add(entry, body);
        }
        let direct = Chunk::direct_entries(std::slice::from_ref(&chunk));
        ir.push_str(&chunk.finish(&direct));
    }
    // Three results exceed the return budget. Exercise a direct bl through
    // the two-argument entry, with the canonical entry still callable.
    let words = [0x48000009, blr, 0x2c030000, 0x80830000, 0x38a00001, blr];
    let text = Image::new(0xa000, &words).polling().code();
    assert!(text.contains("call fastcc i32 @direct_0000A008(ptr %c, ptr %mem, i32"));
    assert!(!text.contains("strictfp"));
    ir.push_str(&text);
    ir.push_str(&Image::new(0x11000, NESTED).polling().code());
    // A switch without interrupt tests: cmplwi r3, 1; bgt 0x27024; r3 *= 4; CTR = r3 + 0x27020; bctr.
    let words = [
        0x28030001,
        0x41810020,
        0x3c000002,
        0x5463103a,
        0x30007020,
        0x7c030214,
        0x7c0903a6,
        ppc::BCTR,
        0x48000008,
        0x48000004,
        blr,
    ];
    let mut rpx = Rpx::from_code(0x27000, 0x27000, &words);
    rpx.code_pointers.push(0x27020);
    let text = Image::from(rpx).code();
    assert!(text.contains("i32 159776, label %L159776"));
    ir.push_str(&text);
    ir
}

/// f1 = f2 op f3 and f4, for the operations that take whole pairs.
fn paired(xo: u32) -> u32 {
    4 << 26 | 1 << 21 | 2 << 16 | 4 << 11 | 3 << 6 | xo << 1
}
const PSQ_L: u32 = 0xe0230000; // psq_l f1, 0(r3), 0, qr0
const PSQ_ST: u32 = 0xf0230000; // psq_st f1, 0(r3), 0, qr0

/// Each function works on one pair, with the x86-64 and ARM64 instructions that do so at once.
fn pairs() -> Vec<(
    u32,
    Vec<u32>,
    &'static [&'static str],
    &'static [&'static str],
)> {
    // The registers hold doubles that are likely singles, which the code checks by converting them back.
    const NARROW: &str = "vcvtpd2ps\t";
    let blr = 0x4e800020;
    vec![
        (
            0x30000,
            vec![paired(21), blr],
            &[NARROW, "vcvtps2pd\t", "vaddps\t"],
            &["fcvtn\tv", "fcvtl\tv", "fadd\tv"],
        ),
        (
            0x31000,
            vec![paired(20), blr],
            &[NARROW, "vsubps\t"],
            &["fcvtn\tv", "fsub\tv"],
        ),
        (
            0x32000,
            vec![paired(25), blr],
            &[NARROW, "vmulps\t"],
            &["fcvtn\tv", "fmul\tv"],
        ),
        (
            0x33000,
            vec![paired(12), blr],
            &[NARROW, "vmulps\t"],
            &["fcvtn\tv", "fmul\tv"],
        ),
        (
            0x34000,
            vec![paired(13), blr],
            &[NARROW, "vmulps\t"],
            &["fcvtn\tv", "fmul\tv"],
        ),
        (
            0x35000,
            vec![paired(18), blr],
            &[NARROW, "vdivps\t"],
            &["fcvtn\tv", "fdiv\tv"],
        ),
        (
            0x36000,
            vec![paired(26), blr],
            &["vsqrtpd\t", "vdivpd\t"],
            &["fsqrt\tv", "fdiv\tv"],
        ),
        (
            0x37000,
            vec![paired(29), blr],
            &[NARROW, "vfmadd", "ps\t"],
            &["fcvtn\tv", "fmla\tv"],
        ),
        (
            0x38000,
            vec![paired(14), blr],
            &[NARROW, "vfmadd", "ps\t"],
            &["fcvtn\tv", "fmla\tv"],
        ),
        (
            0x39000,
            vec![paired(15), blr],
            &[NARROW, "vfmadd", "ps\t"],
            &["fcvtn\tv", "fmla\tv"],
        ),
        (
            0x3a000,
            vec![paired(28), blr],
            &[NARROW, "vfmsub", "ps\t"],
            &["fneg\tv", "fmla\tv"],
        ),
        // The negation of the result comes after the operation, which rounds.
        (
            0x3b000,
            vec![paired(31), blr],
            &[NARROW, "vfmadd", "ps\t", "vxorp"],
            &["fmla\tv", "fneg\tv"],
        ),
        (
            0x3c000,
            vec![paired(30), blr],
            &[NARROW, "vfmsub", "ps\t", "vxorp"],
            &["fneg\tv", "fmla\tv", "fneg\tv"],
        ),
        (
            0x3d000,
            vec![paired(23), blr],
            &["vblendvpd\t"],
            &["fcmge\tv", "bsl\t"],
        ),
        (0x3e000, vec![0x10202050, blr], &["vxorp"], &["fneg\tv"]),
        (0x3f000, vec![0x10202210, blr], &["vandp"], &["fabs\tv"]),
        // psq_l f1; ps_add f1, f1, f1; psq_st f1. Nothing leaves single precision.
        (
            0x40000,
            vec![PSQ_L, 0x1021082a, PSQ_ST, blr],
            &["vpshufb\t", "vaddps\t", "vpshufb\t"],
            &["rev32\tv", "fadd\tv", "rev32\tv"],
        ),
        // The same with ps_madd f1, f1, f1, f1.
        (
            0x41000,
            vec![PSQ_L, 0x1021087a, PSQ_ST, blr],
            &["vpshufb\t", "vfmadd", "ps\t", "vpshufb\t"],
            &["rev32\tv", "fmla\tv", "rev32\tv"],
        ),
    ]
}
/// lfs f1, 0(r3); bl; fadds f1, f1, f1; stfs f1, 0(r3); blr, then the callee: fmuls f1, f1, f1; blr. Its argument and
/// its result stay singles.
const SINGLE_CALL: [u32; 7] = [
    0xc0230000, 0x48000011, 0xec21082a, 0xd0230000, 0x4e800020, 0xec210072, 0x4e800020,
];
fn add_function(ir: &mut String, entry: u32, words: &[u32]) {
    ir.push_str(&Image::new(entry, words).polling().code());
}
fn function<'a>(asm: &'a str, name: &str) -> &'a str {
    let (_, body) = asm
        .split_once(&format!("\n{name}:"))
        .unwrap_or_else(|| panic!("no {name}"));
    body.split_once(".size").unwrap().0
}
/// The instructions appear in this order, and none of `scalar` appears.
fn assert_paired(body: &str, instructions: &[&str], scalar: &[&str]) {
    let mut rest = body;
    for instruction in instructions {
        let at = rest
            .find(instruction)
            .unwrap_or_else(|| panic!("no {instruction}:\n{body}"));
        rest = &rest[at + instruction.len()..];
    }
    for instruction in scalar {
        assert!(!body.contains(instruction), "{instruction}:\n{body}");
    }
}

/// ARM64 code from the rule that builds bundles, which has to give the IR its ARM64 paths.
#[test]
fn arm64_code_uses_its_own_instructions() {
    let scratch = crate::title::Staging::new(&std::env::temp_dir().join("llvm-arm64")).unwrap();
    let mut ir = edges();
    for (entry, words) in [
        // fmadd f1, f2, f3, f4; fneg f5, f1
        (0x20000, vec![0xfc2220fa, 0xfca00850, 0x4e800020]),
        // fnmadd f1, f2, f3, f4
        (0x21000, vec![0xfc2220fe, 0x4e800020]),
        // fnmsub f1, f2, f3, f4
        (0x25000, vec![0xfc2220fc, 0x4e800020]),
        // lfs f1, 0(r3); fadds f1, f1, f2
        (0x22000, vec![0xc0230000, 0xec21102a, 0x4e800020]),
        // cntlzw r3, r3; rotlwi r4, r4, 5; isync
        (
            0x23000,
            vec![0x7c630034, 0x5484283e, 0x4c00012c, 0x4e800020],
        ),
        // lwarx r4, 0, r3; stwcx. r4, 0, r3
        (0x24000, vec![0x7c801828, 0x7c80192d, 0x4e800020]),
    ] {
        add_function(&mut ir, entry, &words);
    }
    for (entry, words, ..) in pairs() {
        add_function(&mut ir, entry, &words);
    }
    add_function(&mut ir, 0x42000, &SINGLE_CALL);
    std::fs::write(scratch.path.join("edges.ll"), ir).unwrap();
    let runtime = concat!(env!("CARGO_MANIFEST_DIR"), "/runtime");
    let out = Command::new("make")
        .current_dir(&scratch.path)
        .env_remove("MAKEFLAGS")
        .args([
            "-s",
            "-f",
            &format!("{runtime}/recomp.mk"),
            &format!("RUNTIME={runtime}"),
        ])
        // With -S, clang has no use for the rule's -c.
        // Native Linux Clang may outline atomics. Inspect the Armv8-A LL/SC sequence here.
        .arg("OPT=-O2 -S -mno-outline-atomics -Wno-unused-command-line-argument")
        .args([
            "RPX_TARGET=aarch64-linux-gnu",
            "MARCH=-march=armv8-a",
            "RPX_INNER=1",
            "edges.o",
        ])
        .output()
        .unwrap();
    let errors = String::from_utf8_lossy(&out.stderr);
    assert!(out.status.success() && errors.is_empty(), "{errors}");
    let asm = std::fs::read_to_string(scratch.path.join("edges.o")).unwrap();
    let body = |name: &str| function(&asm, name);
    // preserve_allcc: the vector registers that a C function may overwrite are saved whole.
    for helper in ["cold_nan", "cold_cut", "gather_slow"] {
        assert!(
            body(helper).contains("stp\tq"),
            "{helper}:\n{}",
            body(helper)
        );
    }
    for helper in ["cold_widen", "cold_store32", "gather_append"] {
        assert!(
            !body(helper).contains("stp\tq"),
            "{helper}:\n{}",
            body(helper)
        );
    }
    // fnmadd rounds after the negation; keep the negation after the fused op on both fnmadd and fnmsub.
    for function in ["fn_00020000", "fn_00021000"] {
        let body = body(function);
        let fma = body
            .find("fmadd\t")
            .unwrap_or_else(|| panic!("no fmadd:\n{body}"));
        let neg = body
            .find("fneg\t")
            .unwrap_or_else(|| panic!("no fneg:\n{body}"));
        assert!(fma < neg, "{body}");
        assert!(!body.contains("fnmadd"), "{body}");
    }
    {
        let body = body("fn_00025000");
        // AArch64 fnmsub computes a*b - c, then fneg negates after rounding.
        let fma = body
            .find("fnmsub\t")
            .or_else(|| body.find("fmsub\t"))
            .unwrap_or_else(|| panic!("no fused sub:\n{body}"));
        let neg = body
            .find("fneg\t")
            .unwrap_or_else(|| panic!("no fneg:\n{body}"));
        assert!(fma < neg, "{body}");
    }
    assert!(body("fn_00022000").contains("cold_widen"));
    for (entry, _, _, instructions) in pairs() {
        let body = body(&format!("fn_{entry:08X}"));
        assert_paired(
            body,
            instructions,
            &["fcvt\t", "fmadd", "fmsub", "fnm", "bl\tfma", "bl\tsqrt"],
        );
    }
    assert!(!body("fn_00042000").contains("fcvt\ts"));
    // A pair with a denormal or a NaN takes the slow path.
    let load = body("fn_00040000");
    assert!(
        load.contains("cmhi\tv") && load.contains("cold_fadd_pair"),
        "{load}"
    );
    for (function, instructions) in [
        ("fn_00001000", &["rev\t"][..]),
        ("fn_00010000", &["fadd\t", "fcvtn\t"]),
        ("fn_00023000", &["clz\t", "ror\t", "dmb\tishld"]),
        ("fn_00024000", &["ldar\t", "ldaxr\t", "stlxr\t"]),
    ] {
        for instruction in instructions {
            assert!(
                body(function).contains(instruction),
                "{instruction}:\n{}",
                body(function)
            );
        }
    }
}

#[test]
fn edge_cases_have_their_exact_results() {
    let mut ir = edges();
    for (entry, words, ..) in pairs() {
        add_function(&mut ir, entry, &words);
    }
    add_function(&mut ir, 0x42000, &SINGLE_CALL);
    #[cfg(target_arch = "x86_64")]
    ir.push_str(
        r#"
define hidden i32 @check_preserve_all_ymm(ptr noalias %c, ptr %mem, ptr %in, ptr %out, i32 %ea) strictfp {
  %v0 = load <4 x double>, ptr %in, align 32
  %v1 = call <4 x double> asm sideeffect "", "=x,0"(<4 x double> %v0)
  %a = call preserve_allcc double @cold_nan(i32 2139095041) strictfp
  %v2 = call <4 x double> asm sideeffect "", "=x,0"(<4 x double> %v1)
  %b = call preserve_allcc i32 @cold_cut(double 0x3FF0000000000001) strictfp
  %v3 = call <4 x double> asm sideeffect "", "=x,0"(<4 x double> %v2)
  call preserve_allcc void @cold_store32(ptr %c, i32 %ea, i32 3735928559)
  %v4 = call <4 x double> asm sideeffect "", "=x,0"(<4 x double> %v3)
  %e = call preserve_allcc <2 x double> @cold_estimate(<2 x double> <double 3.0, double 3.0>, i32 0, i1 true, i1 true) strictfp
  %v5 = call <4 x double> asm sideeffect "", "=x,0"(<4 x double> %v4)
  store <4 x double> %v5, ptr %out, align 32
  %ab = bitcast double %a to i64
  %at = trunc i64 %ab to i32
  %res = xor i32 %at, %b
  ret i32 %res
}
"#,
    );
    run_ir(&ir, include_str!("../../tests/ir_edges_test.cpp"));
    #[cfg(target_arch = "x86_64")]
    check_x86_assembly(&ir);
}

#[cfg(target_arch = "x86_64")]
fn check_x86_assembly(ir: &str) {
    let scratch = crate::title::Staging::new(&std::env::temp_dir().join("x86")).unwrap();
    let ll = scratch.path.join("edges.ll");
    std::fs::write(&ll, ir).unwrap();
    let asm = Command::new("clang")
        .args([
            "-O2",
            "-march=x86-64-v3",
            "-Wno-override-module",
            "-fPIC",
            "-x",
            "ir",
            "-S",
            "-o",
            "-",
        ])
        .arg(ll)
        .output()
        .unwrap();
    assert!(
        asm.status.success(),
        "{}",
        String::from_utf8_lossy(&asm.stderr)
    );
    let asm_text = String::from_utf8(asm.stdout).unwrap();
    for (entry, _, instructions, _) in pairs() {
        let body = function(&asm_text, &format!("fn_{entry:08X}"));
        assert_paired(
            body,
            instructions,
            &[
                "addsd", "mulsd", "divsd", "sqrtsd", "sd2ss", "ss2sd", "call",
            ][..if matches!(entry, 0x30000..=0x3c000 | 0x40000 | 0x41000) {
                6
            } else {
                7
            }],
        );
    }
    assert!(!function(&asm_text, "fn_00042000").contains("sd2ss"));
    let helper_body = |helper: &str| {
        asm_text
            .split_once(helper)
            .unwrap_or_else(|| panic!("missing {helper} in x86-64-v3 assembly"))
            .1
            .split_once(".size")
            .unwrap()
            .0
    };
    for helper in ["cold_store32:", "gather_append:"] {
        let body = helper_body(helper);
        let vectors = body.contains("xmm") || body.contains("ymm");
        assert!(!vectors, "{helper} saves vectors:\n{body}");
    }
    for helper in [
        "cold_nan:",
        "cold_cut:",
        "gather_slow:",
        "cold_psq_store:",
        "cold_psq_load:",
        "cold_estimate:",
    ] {
        let body = helper_body(helper);
        assert!(
            !body.contains("vzeroupper"),
            "{helper} emitted vzeroupper under preserve_allcc:\n{body}"
        );
    }
}

/// Programs for tests/ir_programs.h: their IR, and the C++ that names them.
struct Programs {
    ir: String,
    tables: String,
    rows: Vec<String>,
}

impl Programs {
    fn new() -> Programs {
        Programs {
            ir: header(true),
            tables: String::from("#include \"ir_programs.h\"\n"),
            rows: Vec::new(),
        }
    }

    /// The C++ initializer of a program that starts at `entry`.
    fn program(
        &mut self,
        entry: u32,
        words: &[u32],
        prefix: &'static str,
        special: bool,
    ) -> String {
        let mut image = Image::new(entry, words).polling();
        image.prefix = prefix;
        image.special_memory = special;
        self.ir.push_str(&image.code());
        let list: String = words.iter().map(|word| format!("{word}u,")).collect();
        writeln!(
            self.tables,
            "static const uint32_t words_{entry:X}[] = {{{list}}};"
        )
        .unwrap();
        format!(
            "{{fn_{entry:08X}, {entry}, words_{entry:X}, {}, {special}}}",
            words.len()
        )
    }

    /// Adds one to the array `programs`: as code that only uses plain memory, or that also uses the gather pipe
    /// and the per-core words, with calls for its stores to them or as in GX2.
    fn add(&mut self, words: &[u32]) {
        let n = self.rows.len();
        let (prefix, special) = [("", false), ("", true), ("gx2_", true)][n / 2 % 3];
        let row = self.program(0x10000 + 0x100 * n as u32, words, prefix, special);
        self.rows.push(row);
    }

    fn name(&mut self, name: &str, words: &[u32]) {
        let row = self.program(0x80000 + self.tables.len() as u32 / 4 * 4, words, "", true);
        writeln!(self.tables, "static const Program {name} = {row};").unwrap();
    }

    fn run(self, march: &str, test: &str) {
        let rows = self.rows.join(",\n");
        let source = format!(
            "{}static const Program programs[] = {{{rows}}};\n{test}",
            self.tables
        );
        run_ir_at(march, &self.ir, &source);
    }
}

/// Random code whose lanes hold singles on some ways to a label and doubles on others. It has branches, a loop that
/// polls, and calls to a function that is inlined or too long for that.
fn branching_singles(below: &mut impl FnMut(u32) -> u32) -> Vec<u32> {
    const BODY: u32 = 3;
    // mflr r9; li r5, 3; mtctr r5
    let mut words = vec![0x7d2802a6, 0x38a00003, 0x7ca903a6];
    let length = 8 + below(20);
    // The body, bdnz, mtlr r9, blr, then the function that it calls.
    let callee = BODY + length + 3;
    for at in BODY..BODY + length {
        words.push(match below(10) {
            0 | 1 => {
                // beq or bne, or the like of another bit, past up to all of the rest
                let skip = 1 + below(BODY + length - at);
                (16 << 26) | ((4 + 8 * below(2)) << 21) | (below(32) << 16) | (skip * 4)
            }
            2 => (18 << 26) | ((callee - at) * 4) | 1,
            // beql or bnel
            3 => {
                (16 << 26)
                    | ((4 + 8 * below(2)) << 21)
                    | (below(32) << 16)
                    | ((callee - at) * 4)
                    | 1
            }
            _ => scalar_single(below),
        });
    }
    // Back to some place in the body.
    words.push(0x42000000 | (((1 + below(length)) * 4).wrapping_neg() & 0xfffc));
    words.extend([0x7d2803a6, 0x4e800020]);
    for _ in 0..if below(3) == 0 { 25 } else { 1 + below(4) } {
        words.push(scalar_single(below));
    }
    words.push(0x4e800020);
    words
}

/// One instruction on few registers, so that the operands overlap.
fn scalar_single(below: &mut impl FnMut(u32) -> u32) -> u32 {
    let [d, a, b, c] = [(); 4].map(|()| 1 + below(5));
    let offset = (3 << 16) | (below(16) * 4);
    let fused = 28 + below(4);
    match below(24) {
        0..=2 => 48 << 26 | d << 21 | offset,
        3 => 52 << 26 | d << 21 | offset,
        4..=6 => x_form(59, d, a, b, [18, 20, 21][below(3) as usize]),
        7 => x_form(59, d, a, 0, 25) | c << 6,
        8 | 9 => x_form(59, d, a, b, fused) | c << 6,
        // fadd, whose result is no single
        10 => x_form(63, d, a, b, 21),
        // frsp, and fctiwz or mffs
        11 => x_form(63, d, 0, b, 12),
        12 => x_form(63, d, 0, b, 15),
        13 => x_form(63, d, 0, 0, 583),
        // fneg, fmr, fnabs and fabs
        14 => x_form(63, d, 0, b, [40, 72, 136, 264][below(4) as usize]),
        15 => x_form(63, d, a, b, 23) | c << 6,
        16 => x_form(63, 4 * below(8), a, b, 0),
        // mtfsb0 and mtfsb1 of NI and both rounding bits
        17 => x_form(63, 29 + below(3), 0, 0, [38, 70][below(2) as usize]),
        18 => x_form(4, d, a, b, [528, 560, 592, 624][below(4) as usize]),
        // ps_neg, ps_mr, ps_nabs and ps_abs
        19 | 20 => x_form(4, d, 0, b, [40, 72, 136, 264][below(4) as usize]),
        21 => x_form(4, d, a, b, 23) | c << 6,
        // ps_sum0, ps_sum1, ps_muls0, ps_muls1, ps_madds0, ps_madds1
        22 => x_form(4, d, a, b, 10 + below(6)) | c << 6,
        _ => x_form(4, d, a, b, fused) | c << 6,
    }
}

/// Runs random paired-single code and the interpreter on the same registers and memory.
#[test]
fn random_paired_singles_match_the_interpreter() {
    // x86-64 without FMA instructions calls the C library's fma.
    let levels = if cfg!(target_arch = "x86_64") {
        &["", "x86-64"][..]
    } else {
        &[""]
    };
    std::thread::scope(|scope| {
        for level in levels {
            scope.spawn(|| run_random_paired_singles(level));
        }
    });
}

fn run_random_paired_singles(march: &str) {
    let mut seed = 0x9e37_79b9u32;
    let mut below = |n: u32| {
        seed ^= seed << 13;
        seed ^= seed >> 17;
        seed ^= seed << 5;
        (seed >> 8) % n
    };
    let mut programs = Programs::new();
    for n in 0..240 {
        // li r5, 3; mtctr r5. Half of the programs are loops.
        let looped = n % 2 != 0;
        let mut words = if looped {
            vec![0x38a00003, 0x7ca903a6]
        } else {
            vec![]
        };
        let length = 2 + below(12);
        for _ in 0..length {
            // Few registers, so that the operands overlap.
            let mut reg = || 1 + below(5);
            let (d, a, b, m) = (reg(), reg(), reg(), reg());
            let load = d << 21 | 3 << 16 | below(2) << 15 | below(2) << 13 | below(16) << 2;
            words.push(match below(21) {
                0..=2 => 56 << 26 | load,
                3 | 4 => 60 << 26 | load,
                // psq_lu and psq_stu by 8
                5 => (57 + 4 * below(2)) << 26 | load & !0xfff | 8,
                6 => (48 + 4 * below(2)) << 26 | d << 21 | 3 << 16 | (below(16) * 4),
                7 => 59 << 26 | d << 21 | a << 16 | b << 11 | 21 << 1,
                // mtfsb0 and mtfsb1 of NI and both rounding bits
                8 => 63 << 26 | (29 + below(3)) << 21 | [38, 70][below(2) as usize] << 1,
                9 | 10 => {
                    let xo = [40, 72, 136, 264, 528, 560, 592, 624][below(8) as usize];
                    let a = if xo < 528 { 0 } else { a };
                    4 << 26 | d << 21 | a << 16 | b << 11 | xo << 1
                }
                11 => {
                    // psq_lx, psq_stx and, from r3 only, their update forms
                    let xo = [6, 7, 38, 39][below(4) as usize];
                    let (a, b) = if xo < 32 && below(2) == 0 {
                        (0, 3)
                    } else {
                        (3, 10)
                    };
                    x_form(4, d, a, b, xo) | below(2) << 10 | (below(2) * 2) << 7
                }
                // ps_cmp into any field
                12 => x_form(4, 4 * below(8), a, b, 32 * below(4)),
                13 => x_form(59, d, 0, b, 24), // fres
                14 => x_form(63, d, 0, b, 26), // frsqrte
                _ => {
                    let xo = [
                        10, 11, 12, 13, 14, 15, 18, 20, 21, 23, 24, 25, 26, 28, 29, 30, 31,
                    ][below(17) as usize];
                    4 << 26 | d << 21 | a << 16 | b << 11 | m << 6 | xo << 1
                }
            });
        }
        if looped {
            words.push(0x42000000 | (length * 4).wrapping_neg() & 0xfffc);
        }
        words.push(0x4e800020);
        programs.add(&words);
    }
    for _ in 0..400 {
        let words = branching_singles(&mut below);
        programs.add(&words);
    }
    // f4 = f1 op f3 and f2, mtfsb1 of NI or a rounding bit, and the same into f5, which LLVM must not take from f4.
    for (op, xo) in [
        (63, 29),
        (59, 29),
        (59, 25),
        (59, 21),
        (59, 20),
        (59, 18),
        (4, 29),
        (4, 25),
        (4, 21),
        (4, 20),
        (4, 18),
    ] {
        let b = if xo == 25 { 0 } else { 3 };
        let c = if matches!(xo, 25 | 29) { 2 } else { 0 };
        for bit in 29..32 {
            let [first, second] = [4, 5].map(|d| x_form(op, d, 1, b, xo) | c << 6);
            programs.add(&[first, x_form(63, bit, 0, 0, 38), second, 0x4e800020]);
        }
    }
    // f4 = f1 op f2 and f3, which come from memory, for the instructions of console_ops and then console_pairs.
    let mut rows = Vec::new();
    for paired in [false, true] {
        let load = if paired { 56 } else { 48 };
        for xo in [29, 28, 31, 30, 25, 21, 20, 18] {
            let (b, c) = match xo {
                21 | 20 => (3, 0),
                18 => (2, 0),
                25 => (0, 2),
                _ => (3, 2),
            };
            let op = x_form(if paired { 4 } else { 59 }, 4, 1, b, xo) | c << 6;
            let mut words: Vec<u32> = (0..3)
                .map(|n| (load << 26) | ((n + 1) << 21) | (3 << 16) | (n * 8))
                .collect();
            words.extend([op, 0x4e800020]);
            rows.push(programs.program(0x70000 + 0x40 * rows.len() as u32, &words, "", true));
        }
    }
    writeln!(
        programs.tables,
        "static const Program reg_console[] = {{{}}};",
        rows.join(",")
    )
    .unwrap();
    // psq_st f1, 0x10c(r1), 0, qr0; blr
    programs.name(
        "reg_wrap",
        &[60 << 26 | 1 << 21 | 1 << 16 | 0x10c, 0x4e800020],
    );
    // psq_l f1, 0(r3), 0, qr0; ps_mr f1, f1; blr
    programs.name(
        "reg_ni_denorm",
        &[
            56 << 26 | 1 << 21 | 3 << 16,
            4 << 26 | 1 << 21 | 1 << 11 | 72 << 1,
            0x4e800020,
        ],
    );
    // ps_mr f2, f1; ps_neg f3, f1; ps_abs f4, f1; ps_nabs f5, f1; ps_merge01 f6, f3, f4; psq_st f6, 0(r3), 0, qr0; blr
    programs.name(
        "reg_nan_bits",
        &[
            4 << 26 | 2 << 21 | 1 << 11 | 72 << 1,
            4 << 26 | 3 << 21 | 1 << 11 | 40 << 1,
            4 << 26 | 4 << 21 | 1 << 11 | 264 << 1,
            4 << 26 | 5 << 21 | 1 << 11 | 136 << 1,
            4 << 26 | 6 << 21 | 3 << 16 | 4 << 11 | 560 << 1,
            60 << 26 | 6 << 21 | 3 << 16,
            0x4e800020,
        ],
    );
    // li r5, 2; mtctr r5; loop: ps_add f1, f1, f2; bdnz loop; blr (attention fires on back-edge after first ps_add)
    programs.name(
        "reg_interrupt",
        &[
            0x38a00002,
            0x7ca903a6,
            4 << 26 | 1 << 21 | 1 << 16 | 2 << 11 | 21 << 1,
            0x4200fffc,
            0x4e800020,
        ],
    );
    // li r5, 2; mtctr r5; loop: frsqrte f1, f3; ps_add f4, f1, f1; fadds f1, f3, f3; bdnz loop; blr
    // Both lanes of f1 hold the same single at the poll, and only the second one matters after it.
    programs.name(
        "reg_second_lane",
        &[
            0x38a00002,
            0x7ca903a6,
            x_form(63, 1, 0, 3, 26),
            x_form(4, 4, 1, 1, 21),
            x_form(59, 1, 3, 3, 21),
            0x4200fff4,
            0x4e800020,
        ],
    );
    // li r5, 2; mtctr r5; loop: fadds f2, f2, f1; bdnz loop; blr
    // The single of the argument outlives the poll.
    programs.name(
        "reg_argument",
        &[
            0x38a00002,
            0x7ca903a6,
            x_form(59, 2, 2, 1, 21),
            0x4200fffc,
            0x4e800020,
        ],
    );
    // psq_lux f1, r0, r3, 0, qr0; psq_stux f2, r0, r3, 0, qr0; blr
    programs.name(
        "reg_psq_r0_update",
        &[x_form(4, 1, 0, 3, 38), x_form(4, 2, 0, 3, 39), 0x4e800020],
    );
    // A squared length that is subnormal passes the check for zero. Squaring its reciprocal overflows,
    // and multiplying the zero lane by that would give a NaN.
    // fmadds f2,f1,f1,f0; fcmpu cr0,f2,f0; beqlr; frsqrte f3,f2; fmuls f4,f3,f3; fmuls f5,f3,f7;
    // fnmsubs f4,f4,f2,f6; fmuls f3,f4,f5; ps_muls0 f1,f1,f3; blr
    programs.name(
        "reg_normalize",
        &[
            x_form(59, 2, 1, 0, 29) | 1 << 6,
            x_form(63, 0, 2, 0, 0),
            0x4d820020,
            x_form(63, 3, 0, 2, 26),
            x_form(59, 4, 3, 0, 25) | 3 << 6,
            x_form(59, 5, 3, 0, 25) | 7 << 6,
            x_form(59, 4, 4, 6, 30) | 2 << 6,
            x_form(59, 3, 4, 0, 25) | 5 << 6,
            x_form(4, 1, 1, 0, 12) | 3 << 6,
            0x4e800020,
        ],
    );
    programs.run(march, include_str!("../../tests/ir_pairs_test.cpp"));
}

/// Runs random integer, CR and load and store code and the interpreter on the same registers and memory.
#[test]
fn random_integer_code_matches_the_interpreter() {
    let mut seed = 0x9e37_79b9u32;
    let mut below = |n: u32| {
        seed ^= seed << 13;
        seed ^= seed >> 17;
        seed ^= seed << 5;
        (seed >> 8) % n
    };
    let (load, store) = (|xo| x_form(31, 6, 3, 10, xo), |xo| x_form(31, 5, 3, 10, xo));
    let blr = 0x4e800020;
    // One of each memory access by itself, then forms that write the base or have none.
    let mut programs: Vec<Vec<u32>> = INDEXED[..4].iter().map(|&xo| vec![load(xo), blr]).collect();
    programs.extend(INDEXED[4..].iter().map(|&xo| vec![store(xo), blr]));
    programs.extend([
        vec![0xacc30006, blr],                // lhau r6, 6(r3)
        vec![0xac630006, blr],                // lhau r3, 6(r3)
        vec![0xa8c0ff40, blr],                // lha r6, -192(0)
        vec![0xacc04010, blr],                // lhau r6, 0x4010(0)
        vec![x_form(31, 3, 3, 10, 375), blr], // lhaux r3, r3, r10
        vec![x_form(31, 6, 0, 3, 375), blr],  // lhaux r6, 0, r3
        vec![x_form(31, 3, 0, 3, 534), blr],  // lwbrx r3, 0, r3
        vec![x_form(31, 5, 0, 3, 662), blr],  // stwbrx r5, 0, r3
    ]);
    // mfxer after writes of XER that the function still holds in locals: mtxer, and addo.
    programs.extend([
        vec![spr_form(4, 1, 467), spr_form(5, 1, 339), blr],
        vec![x_form(31, 4, 5, 6, 778), spr_form(7, 1, 339), blr],
    ]);
    // A loop that ends with a new r1 and starts by writing it: li r11, 3; mtctr r11; mr r1, r3; addi r1, r1, -16; bdnz
    programs.push(vec![
        0x39600003, 0x7d6903a6, 0x7c611b78, 0x3821fff0, 0x4200fff8, blr,
    ]);
    for n in 0..240 {
        // li r11, 3; mtctr r11. Half of the programs are loops.
        let looped = n % 2 != 0;
        let mut words = if looped {
            vec![0x39600003, 0x7d6903a6]
        } else {
            vec![]
        };
        let length = 2 + below(12);
        for _ in 0..length {
            // Few registers, so that the operands overlap.
            let mut reg = || 4 + below(5);
            let (d, a, b) = (reg(), reg(), reg());
            let record = below(2);
            words.push(match below(17) {
                0..=2 => x_form(31, d, a, b, CARRY[below(8) as usize]) | below(2) << 10 | record,
                3 => x_form(31, d, a, b, LOGIC[below(4) as usize]) | record,
                4 => x_form(31, d, a, b, 792) | record,
                5 | 6 => x_form(
                    19,
                    below(32),
                    below(32),
                    below(32),
                    CR_LOGIC[below(8) as usize],
                ),
                7 => x_form(19, 4 * below(8), 4 * below(8), 0, 0),
                8 => x_form(31, d, 0, 0, 144) | below(256) << 12,
                9 => [x_form(31, d, 0, 0, 19), 0x7c0902a6 | d << 21][below(2) as usize],
                10 => x_form(31, d, 3, 10, INDEXED[below(6) as usize]),
                11 => spr_form(d, 268 + below(2), 371), // mftb, mftbu
                12 => spr_form(d, 1, [339, 467][below(2) as usize]), // XER
                13 => {
                    // The GQRs and their user-mode copies
                    let spr = 896 + 16 * below(2) + below(8);
                    spr_form(d, spr, [339, 467][below(2) as usize])
                }
                14 => {
                    // dcbz and dcbz_l
                    let (a, b) = [(3, 10), (0, 3), (10, 3)][below(3) as usize];
                    x_form([31, 4][below(2) as usize], 0, a, b, 1014)
                }
                _ => [
                    43 << 26 | d << 21 | 3 << 16 | below(4) << 1,
                    x_form(63, 1 + below(5), 0, 1 + below(5), 136),
                    x_form(31, 0, 3, 10, 54),
                    x_form(31, 0, 0, 0, 598),
                ][below(4) as usize],
            });
        }
        if looped {
            words.push(0x42000000 | (length * 4).wrapping_neg() & 0xfffc);
        }
        words.push(blr);
        programs.push(words);
    }
    let mut tested = Programs::new();
    for words in &programs {
        tested.add(words);
    }
    tested.run("", include_str!("../../tests/ir_integer_test.cpp"));
}
