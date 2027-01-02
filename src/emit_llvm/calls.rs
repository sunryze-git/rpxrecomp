//! Lowers calls, returns, traps and the other ways out of a function.
use super::Builder;
use super::context::{Boundary, Effects};
use super::float::offsets;
use std::fmt::Write;

impl Builder {
    pub(super) fn poll(&mut self, pc: u32, live: u64) {
        self.poll_label(pc, "", live);
    }
    /// `live` are the FP lanes whose value still matters after it. An interrupt gives the registers back as they were,
    /// so singles and equal lanes stay so.
    pub(super) fn poll_label(&mut self, pc: u32, tag: &str, live: u64) {
        self.effects = Effects::ALL;
        self.polls += 1;
        let p = self.ptr(712);
        let att = self.value(format!("load atomic i8, ptr {p} monotonic, align 1"));
        let test = self.value(format!("icmp ne i8 {att}, 0"));
        writeln!(
            self.code,
            "  br i1 {test}, label %interrupt{pc}{tag}, label %resume{pc}{tag}, !prof !0\ninterrupt{pc}{tag}:"
        )
        .unwrap();
        let before = self.fp_state();
        let live = self.held_lanes(live);
        self.stale &= live;
        self.cold = true;
        self.sync(false);
        self.cold = false;
        writeln!(
            self.code,
            "  call void @ppc_interrupt(ptr %c, i32 {pc}) strictfp"
        )
        .unwrap();
        self.sync(true);
        self.resume_fp(before);
        self.reload_singles(live);
        for off in offsets(before.0.carried() & live) {
            self.carry(off);
        }
        writeln!(self.code, "  br label %resume{pc}{tag}\nresume{pc}{tag}:").unwrap();
        self.joins = true;
    }
    /// A call that never returns. What follows it in the body is dead code, in a block of its own.
    pub(super) fn stop(&mut self, pc: u32, call: String) {
        self.effects = Effects::ALL;
        self.sync(false);
        self.next += 1;
        writeln!(
            self.code,
            "  call void {call} strictfp\n  unreachable\ndead{pc}_{}:",
            self.next
        )
        .unwrap();
        self.joins = true;
    }
    pub(super) fn bad_branch(&mut self, pc: u32, target: u32) {
        self.bad_branches += 1;
        self.stop(
            pc,
            format!("@ppc_bad_branch(ptr %c, i32 {pc}, i32 {target})"),
        );
    }
    /// Runs `call` with every register in the context, where it may read and change them.
    pub(super) fn runtime_call(&mut self, call: String) {
        self.effects = Effects::ALL;
        self.sync(false);
        writeln!(self.code, "  call void {call} strictfp").unwrap();
        self.sync(true);
    }
    /// Continues in `callee`, a symbol or a pointer. The context is up to date.
    fn leave_for(&mut self, callee: &str) {
        self.tail = true;
        if self.longjmp.is_none() && !self.scope {
            writeln!(
                self.code,
                "  musttail call void {callee}(ptr %c) strictfp\n  ret void"
            )
            .unwrap();
            return;
        }
        writeln!(self.code, "  call void {callee}(ptr %c) strictfp").unwrap();
        self.leave();
    }
    /// Returns to the caller. In a function that may longjmp, an LR or r1 other than the one it was
    /// entered with resumes the setjmp that saved them.
    fn leave(&mut self) {
        if let Some((lr, r1)) = self.longjmp.clone() {
            let mut differs = Vec::new();
            for (offset, entered) in [(640, lr), (4, r1)] {
                let p = self.ptr(offset);
                let v = self.value(format!("load i32, ptr {p}"));
                differs.push(self.value(format!("icmp ne i32 {v}, {entered}")));
            }
            let jumps = self.value(format!("or i1 {}, {}", differs[0], differs[1]));
            let n = self.next;
            writeln!(
                self.code,
                "  br i1 {jumps}, label %jump{n}, label %return{n}, !prof !0\njump{n}:\n  \
                 call void @ppc_guest_longjmp(ptr %c) strictfp\n  br label %return{n}\nreturn{n}:"
            )
            .unwrap();
        }
        self.end_scope();
    }
    /// Returns without that check. No record of this frame outlives it.
    pub(super) fn end_scope(&mut self) {
        if self.scope {
            self.code
                .push_str("  call void @ppc_scope_end(ptr %c, ptr %frame) strictfp\n");
        }
        self.code.push_str("  ret void\n");
    }
    pub(super) fn return_to_caller(&mut self) {
        if self.longjmp.is_none() && !self.scope {
            let singles = self.single_results();
            self.boundary_with(false, Boundary::Return, singles);
        } else {
            self.tail = true;
            self.sync(false);
            self.leave();
        }
    }
    /// Calls `callee`, which a C++ exception can leave for the landing pad.
    pub(super) fn invoke(&mut self, pc: u32, callee: &str, pad: u32) {
        self.effects = Effects::ALL;
        self.sync(false);
        let landed = self.value(format!(
            "call i32 @ppc_guest_invoke(ptr %c, ptr {callee}, i32 {pad}) strictfp"
        ));
        let landed = self.value(format!("icmp ne i32 {landed}, 0"));
        writeln!(
            self.code,
            "  br i1 {landed}, label %pad{pc}, label %landed{pc}, !prof !0\npad{pc}:"
        )
        .unwrap();
        let pad = format!("fn_{pad:08X}");
        self.leave_for(&format!("@{pad}"));
        self.refs.insert(pad);
        writeln!(self.code, "landed{pc}:").unwrap();
        self.sync(true);
    }
    /// Calls a setjmp or save point, which `record` registers with this call's jump buffer. Resuming
    /// it later continues after the call, with the registers in the context.
    pub(super) fn call_setjmp(&mut self, pc: u32, record: &str, target: u32) {
        self.scope = true;
        self.tail = true;
        self.effects = Effects::ALL;
        self.sync(false);
        writeln!(self.prelude, "  %jump{pc} = alloca [512 x i8], align 16").unwrap();
        let resumed = self.value(format!(
            "call i32 @ppc_save_jump(ptr %c, ptr %jump{pc}) returns_twice strictfp"
        ));
        let first = self.value(format!("icmp eq i32 {resumed}, 0"));
        let name = format!("fn_{target:08X}");
        writeln!(
            self.code,
            "  br i1 {first}, label %first{pc}, label %resumed{pc}\nfirst{pc}:\n  \
             call void @{record}(ptr %c, ptr %jump{pc}, ptr %frame) strictfp\n  \
             call void @{name}(ptr %c) strictfp\n  br label %resumed{pc}\nresumed{pc}:"
        )
        .unwrap();
        self.refs.insert(name);
        self.sync(true);
    }
    /// Leaves for the function whose address is in CTR.
    pub(super) fn tail_indirect(&mut self, pc: u32, polls: bool) {
        let ctr = self.read(644, "i32");
        if polls {
            let back = self.value(format!("icmp ule i32 {ctr}, {pc}"));
            writeln!(
                self.code,
                "  br i1 {back}, label %ipoll{pc}, label %igo{pc}, !prof !0\nipoll{pc}:"
            )
            .unwrap();
            self.poll_label(pc, "_i", !0);
            writeln!(self.code, "  br label %igo{pc}\nigo{pc}:").unwrap();
        }
        self.effects = Effects::ALL;
        self.sync(false);
        let target = self.value(format!("call ptr @ir_lookup(i32 {ctr}) strictfp"));
        self.leave_for(&target);
    }
    pub(super) fn tail(&mut self, name: String) {
        self.sync(false);
        self.leave_for(&format!("@{name}"));
        self.refs.insert(name);
    }
    /// tw and twi: ends the program if a condition in `to` holds.
    pub(super) fn trap(&mut self, pc: u32, to: u32, l: &str, r: &str) {
        let mut any = "false".to_string();
        for (bit, predicate) in [(16, "slt"), (8, "sgt"), (4, "eq"), (2, "ult"), (1, "ugt")] {
            if to & bit != 0 {
                let test = self.value(format!("icmp {predicate} i32 {l}, {r}"));
                any = self.value(format!("or i1 {any}, {test}"));
            }
        }
        writeln!(
            self.code,
            "  br i1 {any}, label %trap{pc}, label %pass{pc}, !prof !0\ntrap{pc}:"
        )
        .unwrap();
        let before = self.fp_state();
        self.stop(pc, format!("@ppc_trap(ptr %c, i32 {pc})"));
        self.resume_fp(before);
        writeln!(self.code, "  br label %pass{pc}\npass{pc}:").unwrap();
        self.joins = true;
    }
}
