; What depends on FPSCR's rounding mode or NI reads inaccessible memory, where LLVM keeps the host's mode. With
; memory(none), LLVM would reuse a result from before a change of the mode.
declare double @ir_nan(i32) cold nounwind willreturn memory(none)
declare i32 @ir_cut(double) cold nounwind willreturn memory(none)
declare void @ir_fpscr(ptr, i32, i32, i32)
declare void @ppc_interrupt(ptr, i32) cold
declare void @ppc_trap(ptr, i32) cold noreturn
declare void @ppc_syscall(ptr, i32)
declare void @ppc_unsupported(ptr, i32, i32) cold noreturn
declare void @ppc_bad_branch(ptr, i32, i32) cold noreturn
; Guest setjmp, longjmp and exceptions (ppc_support.cpp). The size of a jump buffer in the generated
; code is checked there.
declare i32 @ppc_save_jump(ptr, ptr) returns_twice
declare void @ppc_save_point(ptr, ptr, ptr)
declare void @ppc_guest_setjmp(ptr, ptr, ptr)
declare void @ppc_guest_longjmp(ptr) cold
declare i32 @ppc_guest_invoke(ptr, ptr, i32)
declare void @ppc_scope_end(ptr, ptr)
declare ptr @llvm.frameaddress.p0(i32)
declare i64 @ppc_timebase()
declare i32 @llvm.fshl.i32(i32,i32,i32)
declare i16 @llvm.bswap.i16(i16)
declare i32 @llvm.bswap.i32(i32)
declare i64 @llvm.bswap.i64(i64)
declare double @llvm.experimental.constrained.fadd.f64(double,double,metadata,metadata)
declare double @llvm.experimental.constrained.fsub.f64(double,double,metadata,metadata)
declare double @llvm.experimental.constrained.fmul.f64(double,double,metadata,metadata)
declare float @llvm.experimental.constrained.fptrunc.f32.f64(double,metadata,metadata)
declare double @llvm.experimental.constrained.fpext.f64.f32(float,metadata)
declare float @llvm.experimental.constrained.sitofp.f32.i32(i32,metadata,metadata)
declare float @llvm.experimental.constrained.fmul.f32(float,float,metadata,metadata)
declare i32 @llvm.experimental.constrained.fptosi.i32.f64(double,metadata)
!0 = !{!"branch_weights", i32 1, i32 2000}
; What the summary overflow, overflow and carry bytes can hold, and a condition field.
!1 = !{i8 0, i8 2}
!2 = !{i8 0, i8 16}

; recomp.mk makes this true when it compiles for ARM64.
@arm64 = internal unnamed_addr constant i1 false

; Single to double without keeping a signaling NaN, for a value that only arithmetic reads. FPCR.FZ flushes
; denormal inputs too, so ARM64 widens them with integers (f32_load_ in ppc.h).
define internal double @extend(float %f) alwaysinline strictfp memory(none) {
  %denormal = call i1 @flushes(float %f)
  br i1 %denormal, label %slow, label %fast, !prof !0
slow:
  %exact = call preserve_allcc double @cold_widen(float %f) strictfp
  ret double %exact
fast:
  %v = call double @llvm.experimental.constrained.fpext.f64.f32(float %f, metadata !"fpexcept.ignore") strictfp
  ret double %v
}
define internal double @widen(float %f) alwaysinline strictfp memory(none) {
  %nan = fcmp uno float %f, 0.0
  %denormal = call i1 @flushes(float %f)
  %special = or i1 %nan, %denormal
  br i1 %special, label %slow, label %fast, !prof !0
slow:
  %exact = call preserve_allcc double @cold_widen(float %f) strictfp
  ret double %exact
fast:
  %v = call double @llvm.experimental.constrained.fpext.f64.f32(float %f, metadata !"fpexcept.ignore") strictfp
  ret double %v
}
define internal i32 @cut(double %v) alwaysinline strictfp memory(none) {
  %f = call float @llvm.experimental.constrained.fptrunc.f32.f64(double %v, metadata !"round.dynamic", metadata !"fpexcept.ignore") strictfp
  %back = call double @llvm.experimental.constrained.fpext.f64.f32(float %f, metadata !"fpexcept.ignore") strictfp
  %loss = fcmp une double %back, %v
  br i1 %loss, label %slow, label %fast, !prof !0
slow:
  %exact = call preserve_allcc i32 @cold_cut(double %v) strictfp
  ret i32 %exact
fast:
  %bits = bitcast float %f to i32
  ret i32 %bits
}
declare <4 x i32> @llvm.bswap.v4i32(<4 x i32>)
@ppc_code_table = external hidden global ptr
@ppc_code_base = external hidden global i32
@ppc_code_size = external hidden global i32
declare ptr @ppc_lookup_slow(i32) cold
define internal ptr @ir_lookup(i32 %target) alwaysinline strictfp {
  %base = load i32, ptr @ppc_code_base
  %offset = sub i32 %target, %base
  %size = load i32, ptr @ppc_code_size
  %outside = icmp uge i32 %offset, %size
  br i1 %outside, label %slow, label %lookup, !prof !0
lookup:
  %table = load ptr, ptr @ppc_code_table
  %index = lshr i32 %offset, 2
  %slot = getelementptr ptr, ptr %table, i32 %index
  %fn = load ptr, ptr %slot
  %missing = icmp eq ptr %fn, null
  br i1 %missing, label %slow, label %found, !prof !0
found:
  ret ptr %fn
slow:
  %fallback = call ptr @ppc_lookup_slow(i32 %target) strictfp
  ret ptr %fallback
}
@ir_mem_base = external hidden constant ptr
declare {i32,i1} @llvm.sadd.with.overflow.i32(i32,i32)
declare {i32,i1} @llvm.ssub.with.overflow.i32(i32,i32)
declare {i32,i1} @llvm.smul.with.overflow.i32(i32,i32)
declare double @llvm.experimental.constrained.fma.f64(double,double,double,metadata,metadata)
declare double @llvm.experimental.constrained.uitofp.f64.i32(i32,metadata,metadata)
declare double @llvm.arithmetic.fence.f64(double)
declare double @llvm.fabs.f64(double)
; LLVM merges a negation of the result into ARM64's fnmadd, which rounds after negating: wrong when FPSCR
; rounds up or down. The fence keeps them apart and costs no instruction.
define internal double @fused(double %a, double %b, double %c) alwaysinline strictfp memory(inaccessiblemem: read) {
  %v = call double @llvm.experimental.constrained.fma.f64(double %a, double %b, double %c, metadata !"round.dynamic", metadata !"fpexcept.ignore") strictfp
  %arm64 = load i1, ptr @arm64
  br i1 %arm64, label %fence, label %done
fence:
  %fenced = call double @llvm.arithmetic.fence.f64(double %v) strictfp
  ret double %fenced
done:
  ret double %v
}
declare i32 @llvm.ctlz.i32(i32,i1)
declare void @ir_multiple(ptr, i32, i32, i32) cold
declare void @ir_string(ptr, i32, i32, i32, i32) cold
declare void @ir_spin() cold

; Save live caller registers only when the exceptional path is actually taken.
; Disable vzeroupper so LLVM does not wipe upper ymm lanes before ret under preserve_allcc. recomp.mk
; drops the attribute for ARM64, which has no such feature.
define internal preserve_allcc double @cold_nan(i32 %bits) cold noinline strictfp memory(none) "target-features"="-vzeroupper" {
  %v = call double @ir_nan(i32 %bits) strictfp
  ret double %v
}
define internal preserve_allcc i32 @cold_cut(double %v) cold noinline strictfp memory(none) "target-features"="-vzeroupper" {
  %bits = call i32 @ir_cut(double %v) strictfp
  ret i32 %bits
}
define internal preserve_allcc double @cold_denormal(i32 %bits) cold noinline strictfp memory(none) {
  %fraction = and i32 %bits, 8388607
  %n = call double @llvm.experimental.constrained.uitofp.f64.i32(i32 %fraction, metadata !"round.dynamic", metadata !"fpexcept.ignore") strictfp
  %v = call double @llvm.experimental.constrained.fmul.f64(double %n, double 0x36A0000000000000, metadata !"round.dynamic", metadata !"fpexcept.ignore") strictfp
  %magnitude = bitcast double %v to i64
  %sign = and i32 %bits, -2147483648
  %wide = zext i32 %sign to i64
  %high = shl i64 %wide, 32
  %out = or i64 %magnitude, %high
  %exact = bitcast i64 %out to double
  ret double %exact
}
; Any single to double, as lfs does.
define internal preserve_allcc double @cold_widen(float %f) cold noinline strictfp memory(none) "target-features"="-vzeroupper" {
  %bits = bitcast float %f to i32
  %nan = fcmp uno float %f, 0.0
  br i1 %nan, label %payload, label %number
payload:
  %kept = call preserve_allcc double @cold_nan(i32 %bits) strictfp
  ret double %kept
number:
  %denormal = call i1 @flushes(float %f)
  br i1 %denormal, label %tiny, label %normal
tiny:
  %exact = call preserve_allcc double @cold_denormal(i32 %bits) strictfp
  ret double %exact
normal:
  %v = call double @llvm.experimental.constrained.fpext.f64.f32(float %f, metadata !"fpexcept.ignore") strictfp
  ret double %v
}
; A pending interrupt. It can move the thread to another core, end its reservation and change memory. The code
; around it goes on with the registers that it holds, and does not expect an interrupt to change them.
define internal preserve_allcc void @interrupted(ptr nocapture %c, i32 %pc) cold noinline "target-features"="-vzeroupper" {
  call void @ppc_interrupt(ptr %c, i32 %pc)
  ret void
}
; ppc_core_ea in ppc.h. The core is 0 to 3, so the remap is a single add.
define internal i32 @ir_core(ptr noalias %c, i32 %ea) alwaysinline memory(argmem: read) {
  %high = icmp uge i32 %ea, -256
  br i1 %high, label %map, label %normal, !prof !0
map:
  %p = getelementptr i8, ptr %c, i64 688
  %n = load i32, ptr %p
  %shift = shl i32 %n, 8
  %delta = add i32 %shift, -130816 ; PPC_CORE_AREA - 0xFFFFFF00
  %result = add i32 %ea, %delta
  ret i32 %result
normal:
  ret i32 %ea
}

; The low %size bytes of %v, big-endian.
define internal void @store_be(ptr %p, i64 %v, i32 %size) alwaysinline {
  switch i32 %size, label %word [i32 1, label %byte i32 2, label %half i32 8, label %double]
byte:
  %b = trunc i64 %v to i8
  store i8 %b, ptr %p, align 1
  ret void
half:
  %h = trunc i64 %v to i16
  %hbe = call i16 @llvm.bswap.i16(i16 %h)
  store i16 %hbe, ptr %p, align 1
  ret void
word:
  %w = trunc i64 %v to i32
  %wbe = call i32 @llvm.bswap.i32(i32 %w)
  store i32 %wbe, ptr %p, align 1
  ret void
double:
  %dbe = call i64 @llvm.bswap.i64(i64 %v)
  store i64 %dbe, ptr %p, align 1
  ret void
}
; The two lanes of a paired store each get their own check.
define internal void @ir_store(ptr noalias %c, ptr %mem, i32 %ea, i64 %v, i32 %width, i1 %mapped) alwaysinline {
  %size = lshr i32 %width, 3
  %gather = call i1 @try_gather(i32 %ea, i64 %v, i32 %size)
  br i1 %gather, label %done, label %ordinary, !prof !0
ordinary:
  %core = call i32 @ir_core(ptr %c, i32 %ea)
  %addr = select i1 %mapped, i32 %ea, i32 %core
  %ix = zext i32 %addr to i64
  %p = getelementptr i8, ptr %mem, i64 %ix
  call void @store_be(ptr %p, i64 %v, i32 %size)
  ret void
done:
  ret void
}

declare double @llvm.experimental.constrained.nearbyint.f64(double,metadata,metadata)
declare double @llvm.experimental.constrained.fdiv.f64(double,double,metadata,metadata)
declare i1 @llvm.experimental.constrained.fcmp.f64(double,double,metadata,metadata)
declare void @ir_zero_divide(ptr) cold

define internal double @ir_convert(double %v, i32 %truncate) alwaysinline strictfp {
  %trunc = icmp ne i32 %truncate, 0
  br i1 %trunc, label %convert, label %round
round:
  ; As in fctiw_, keep FPCR.FZ from flushing a denormal before directed rounding.
  %arm64 = load i1, ptr @arm64
  %raw.bits = bitcast double %v to i64
  %mag = and i64 %raw.bits, 9223372036854775807
  %below = sub i64 %mag, 1
  %tiny = icmp ult i64 %below, 4503599627370495
  %promote = and i1 %arm64, %tiny
  %normal.bits = or i64 %raw.bits, 4503599627370496
  %normal = bitcast i64 %normal.bits to double
  %input = select i1 %promote, double %normal, double %v
  %rounded = call double @llvm.experimental.constrained.nearbyint.f64(double %input, metadata !"round.dynamic", metadata !"fpexcept.ignore") strictfp
  br label %convert
convert:
  %x = phi double [ %v, %0 ], [ %rounded, %round ]
  %high = fcmp oge double %x, 0x41DFFFFFFFC00000
  %low = fcmp ule double %x, 0xC1E0000000000000
  %raw = fptosi double %x to i32
  %upper = select i1 %high, i32 2147483647, i32 %raw
  %result = select i1 %low, i32 -2147483648, i32 %upper
  %bits = zext i32 %result to i64
  %box = or i64 %bits, -2251799813685248
  %out = bitcast i64 %box to double
  ret double %out
}

define internal i32 @ir_compare(ptr noalias %c, double %a, double %b) alwaysinline strictfp {
  %lt = fcmp olt double %a, %b
  %gt = fcmp ogt double %a, %b
  %eq = fcmp oeq double %a, %b
  %eqnan = select i1 %eq, i32 2, i32 1
  %ge = select i1 %gt, i32 4, i32 %eqnan
  %cc = select i1 %lt, i32 8, i32 %ge
  %p = getelementptr i8, ptr %c, i64 684
  %old = load i32, ptr %p
  %masked = and i32 %old, -61441
  %shift = shl i32 %cc, 12
  %new = or i32 %masked, %shift
  store i32 %new, ptr %p
  ret i32 %cc
}

; NI flushes results only, but ARM64 also compares a denormal operand as zero, so ZX takes the bits. LLVM
; would fold them after a plain fcmp.
define internal double @ir_div(ptr noalias %c, double %a, double %b) alwaysinline strictfp {
  %zero = call i1 @llvm.experimental.constrained.fcmp.f64(double %b, double 0.0, metadata !"oeq", metadata !"fpexcept.ignore") strictfp
  br i1 %zero, label %check, label %divide, !prof !0
check:
  %abits = bitcast double %a to i64
  %bbits = bitcast double %b to i64
  %amag = shl i64 %abits, 1
  %bmag = shl i64 %bbits, 1
  %finite = icmp ult i64 %amag, -9007199254740992
  %nonzero = icmp ne i64 %amag, 0
  %exact = icmp eq i64 %bmag, 0
  %raises = and i1 %finite, %nonzero
  %zx = and i1 %raises, %exact
  br i1 %zx, label %raise, label %divide
raise:
  call void @ir_zero_divide(ptr %c) strictfp
  br label %divide
divide:
  %v = call double @llvm.experimental.constrained.fdiv.f64(double %a, double %b, metadata !"round.dynamic", metadata !"fpexcept.ignore") strictfp
  ret double %v
}

@ppc_reserve_versions = external hidden global [4096 x i64]
define internal ptr @slot(i32 %ea) alwaysinline memory(none) {
  %line = lshr i32 %ea, 5
  %index = and i32 %line, 4095
  %p = getelementptr i64, ptr @ppc_reserve_versions, i32 %index
  ret ptr %p
}
define internal i32 @ir_reserve(ptr noalias %c, ptr noalias %mem, i32 %raw) alwaysinline {
  %ea = call i32 @ir_core(ptr %c, i32 %raw)
  %addr = getelementptr i8, ptr %c, i64 692
  %version = getelementptr i8, ptr %c, i64 728
  %value = getelementptr i8, ptr %c, i64 696
  store i32 %ea, ptr %addr
  %slot = call ptr @slot(i32 %ea)
  %seq = load atomic i64, ptr %slot acquire, align 8
  store i64 %seq, ptr %version
  %offset = zext i32 %ea to i64
  %p = getelementptr i8, ptr %mem, i64 %offset
  %v = load atomic i32, ptr %p acquire, align 4
  store i32 %v, ptr %value
  %out = call i32 @llvm.bswap.i32(i32 %v)
  ret i32 %out
}
; docs/internals.md, "Reservations", has the layout of a slot and why these two differ.
define internal i8 @ir_conditional(ptr noalias %c, ptr noalias %mem, i32 %raw, i32 %v) alwaysinline {
entry:
  %ea = call i32 @ir_core(ptr %c, i32 %raw)
  %addr = getelementptr i8, ptr %c, i64 692
  %version = getelementptr i8, ptr %c, i64 728
  %value = getelementptr i8, ptr %c, i64 696
  %saved = load i32, ptr %addr
  %seq = load i64, ptr %version
  %writers = and i64 %seq, 255
  %valid = icmp eq i64 %writers, 0
  %same = icmp eq i32 %ea, %saved
  br i1 %valid, label %address, label %busy
address:
  br i1 %same, label %check, label %done
busy:
  call void @ir_spin() strictfp
  br label %done
check:
  %slot = call ptr @slot(i32 %ea)
  %current = load atomic i64, ptr %slot monotonic, align 8
  %match = icmp eq i64 %seq, %current
  br i1 %match, label %claim, label %done
claim:
  %locked = or i64 %seq, 1
  %take = cmpxchg ptr %slot, i64 %seq, i64 %locked acquire monotonic, align 8
  %claimed = extractvalue {i64,i1} %take, 1
  br i1 %claimed, label %try, label %done
try:
  %prev = load i32, ptr %value
  %offset = zext i32 %ea to i64
  %p = getelementptr i8, ptr %mem, i64 %offset
  %be = call i32 @llvm.bswap.i32(i32 %v)
  %pair = cmpxchg ptr %p, i32 %prev, i32 %be acq_rel monotonic, align 4
  %success = extractvalue {i32,i1} %pair, 1
  %step = select i1 %success, i64 255, i64 -1
  %old = atomicrmw add ptr %slot, i64 %step release, align 8
  %result = select i1 %success, i8 2, i8 0
  br label %done
done:
  %eq = phi i8 [ 0, %address ], [ 0, %busy ], [ 0, %check ], [ 0, %claim ], [ %result, %try ]
  store i32 -1, ptr %addr
  ret i8 %eq
}
define internal i8 @ir_conditional_value(ptr noalias %c, ptr noalias %mem, i32 %raw, i32 %v) alwaysinline {
entry:
  %ea = call i32 @ir_core(ptr %c, i32 %raw)
  %addr = getelementptr i8, ptr %c, i64 692
  %value = getelementptr i8, ptr %c, i64 696
  %saved = load i32, ptr %addr
  %same = icmp eq i32 %ea, %saved
  br i1 %same, label %enter, label %done
enter:
  %slot = call ptr @slot(i32 %ea)
  %first = atomicrmw add ptr %slot, i64 2 acquire, align 8
  br label %check
check:
  %seen = phi i64 [ %first, %enter ], [ %again, %busy ]
  %claimed = trunc i64 %seen to i1
  br i1 %claimed, label %busy, label %try, !prof !0
busy:
  call void @ir_spin() strictfp
  %again = load atomic i64, ptr %slot acquire, align 8
  br label %check
try:
  %prev = load i32, ptr %value
  %offset = zext i32 %ea to i64
  %p = getelementptr i8, ptr %mem, i64 %offset
  %be = call i32 @llvm.bswap.i32(i32 %v)
  %pair = cmpxchg ptr %p, i32 %prev, i32 %be acq_rel monotonic, align 4
  %success = extractvalue {i32,i1} %pair, 1
  %step = select i1 %success, i64 254, i64 -2
  %old = atomicrmw add ptr %slot, i64 %step release, align 8
  %result = select i1 %success, i8 2, i8 0
  br label %done
done:
  %eq = phi i8 [ 0, %entry ], [ %result, %try ]
  store i32 -1, ptr %addr
  ret i8 %eq
}

define internal i32 @psq_single(double %v) alwaysinline strictfp memory(none) {
  %bits = bitcast double %v to i64
  %shift = lshr i64 %bits, 52
  %exp = and i64 %shift, 2047
  %adj = sub i64 %exp, 1
  %tiny = icmp ult i64 %adj, 896
  %f = call i32 @cut(double %v) strictfp
  %out = select i1 %tiny, i32 0, i32 %f
  ret i32 %out
}
; The same for a value that is known to be the single %bits.
define internal i32 @psq_flush(i32 %bits) alwaysinline memory(none) {
  %mag = and i32 %bits, 2147483647
  %below = sub i32 %mag, 1
  %tiny = icmp ult i32 %below, 8388607
  %out = select i1 %tiny, i32 0, i32 %bits
  ret i32 %out
}
define internal void @psq_write(ptr noalias %c, ptr %mem, i32 %ea, double %v) alwaysinline strictfp {
  %out = call i32 @psq_single(double %v) strictfp
  %wide = zext i32 %out to i64
  call void @ir_store(ptr %c, ptr %mem, i32 %ea, i64 %wide, i32 32, i1 true) strictfp
  ret void
}

; Paired singles. Each lane of a value is an ordinary element, so these match the scalar helpers above lane by lane.
declare <2 x double> @llvm.experimental.constrained.fadd.v2f64(<2 x double>,<2 x double>,metadata,metadata)
declare <2 x double> @llvm.experimental.constrained.fsub.v2f64(<2 x double>,<2 x double>,metadata,metadata)
declare <2 x double> @llvm.experimental.constrained.fmul.v2f64(<2 x double>,<2 x double>,metadata,metadata)
declare <2 x double> @llvm.experimental.constrained.fdiv.v2f64(<2 x double>,<2 x double>,metadata,metadata)
declare <2 x double> @llvm.experimental.constrained.fma.v2f64(<2 x double>,<2 x double>,<2 x double>,metadata,metadata)
declare <2 x double> @llvm.experimental.constrained.sqrt.v2f64(<2 x double>,metadata,metadata)
declare double @llvm.experimental.constrained.sqrt.f64(double,metadata,metadata)
declare <2 x float> @llvm.experimental.constrained.fptrunc.v2f32.v2f64(<2 x double>,metadata,metadata)
declare <2 x double> @llvm.experimental.constrained.fpext.v2f64.v2f32(<2 x float>,metadata)
declare <2 x double> @llvm.fabs.v2f64(<2 x double>)
declare <2 x i32> @llvm.bswap.v2i32(<2 x i32>)

define internal i1 @either(<2 x i1> %lanes) alwaysinline memory(none) {
  %mask = sext <2 x i1> %lanes to <2 x i32>
  %bits = bitcast <2 x i32> %mask to i64
  %any = icmp ne i64 %bits, 0
  ret i1 %any
}
define internal preserve_allcc <2 x double> @cold_widen_pair(<2 x float> %f) cold noinline strictfp memory(none) "target-features"="-vzeroupper" {
  %f0 = extractelement <2 x float> %f, i32 0
  %f1 = extractelement <2 x float> %f, i32 1
  %v0 = call double @widen(float %f0) strictfp
  %v1 = call double @widen(float %f1) strictfp
  %low = insertelement <2 x double> poison, double %v0, i32 0
  %v = insertelement <2 x double> %low, double %v1, i32 1
  ret <2 x double> %v
}
define internal <2 x i1> @denormal_pair(<2 x i32> %bits) alwaysinline memory(none) {
  %mag = and <2 x i32> %bits, <i32 2147483647, i32 2147483647>
  %below = sub <2 x i32> %mag, <i32 1, i32 1>
  %lanes = icmp ult <2 x i32> %below, <i32 8388607, i32 8388607>
  ret <2 x i1> %lanes
}
define internal <2 x double> @extend_pair(<2 x float> %f) alwaysinline strictfp memory(none) {
  %bits = bitcast <2 x float> %f to <2 x i32>
  %arm64 = load i1, ptr @arm64
  %denormal = call <2 x i1> @denormal_pair(<2 x i32> %bits)
  %lanes = select i1 %arm64, <2 x i1> %denormal, <2 x i1> zeroinitializer
  %special = call i1 @either(<2 x i1> %lanes)
  br i1 %special, label %slow, label %fast, !prof !0
slow:
  %exact = call preserve_allcc <2 x double> @cold_widen_pair(<2 x float> %f) strictfp
  ret <2 x double> %exact
fast:
  %v = call <2 x double> @llvm.experimental.constrained.fpext.v2f64.v2f32(<2 x float> %f, metadata !"fpexcept.ignore") strictfp
  ret <2 x double> %v
}
; Finds a NaN in the doubles on x86-64. ARM64 needs the bits for denormals anyway.
define internal <2 x double> @widen_pair(<2 x float> %f) alwaysinline strictfp memory(none) {
  %bits = bitcast <2 x float> %f to <2 x i32>
  %arm64 = load i1, ptr @arm64
  %v = call <2 x double> @llvm.experimental.constrained.fpext.v2f64.v2f32(<2 x float> %f, metadata !"fpexcept.ignore") strictfp
  %nan = fcmp uno <2 x double> %v, %v
  %mag = and <2 x i32> %bits, <i32 2147483647, i32 2147483647>
  %nan.bits = icmp ugt <2 x i32> %mag, <i32 2139095040, i32 2139095040>
  %denormal = call <2 x i1> @denormal_pair(<2 x i32> %bits)
  %both = or <2 x i1> %nan.bits, %denormal
  %lanes = select i1 %arm64, <2 x i1> %both, <2 x i1> %nan
  %special = call i1 @either(<2 x i1> %lanes)
  br i1 %special, label %slow, label %fast, !prof !0
slow:
  %exact = call preserve_allcc <2 x double> @cold_widen_pair(<2 x float> %f) strictfp
  ret <2 x double> %exact
fast:
  ret <2 x double> %v
}
; Whether a lane of %v is not the single in %f, so that a store has to cut it.
define internal i1 @inexact_pair(<2 x double> %v, <2 x float> %f) alwaysinline strictfp memory(inaccessiblemem: read) {
  %back = call <2 x double> @llvm.experimental.constrained.fpext.v2f64.v2f32(<2 x float> %f, metadata !"fpexcept.ignore") strictfp
  %lanes = fcmp une <2 x double> %back, %v
  %loss = call i1 @either(<2 x i1> %lanes)
  ret i1 %loss
}
; The reciprocal estimates, which ignore FPSCR[RN] (manual section 2.3.4.2). Each step rounds to nearest.
; Titles run in that mode, so another one takes the slow path, which changes the host's mode twice.
declare void @llvm.set.rounding(i32)
define internal preserve_allcc <2 x double> @cold_estimate(<2 x double> %b, i32 %rn, i1 %root, i1 %single) cold noinline strictfp "target-features"="-vzeroupper" {
  call void @llvm.set.rounding(i32 1) strictfp
  br i1 %root, label %sqrt, label %divide
sqrt:
  %r = call <2 x double> @llvm.experimental.constrained.sqrt.v2f64(<2 x double> %b, metadata !"round.dynamic", metadata !"fpexcept.ignore") strictfp
  br label %divide
divide:
  %d = phi <2 x double> [ %b, %0 ], [ %r, %sqrt ]
  %v = call <2 x double> @llvm.experimental.constrained.fdiv.v2f64(<2 x double> <double 1.0, double 1.0>, <2 x double> %d, metadata !"round.dynamic", metadata !"fpexcept.ignore") strictfp
  br i1 %single, label %narrow, label %done
narrow:
  %f = call <2 x float> @llvm.experimental.constrained.fptrunc.v2f32.v2f64(<2 x double> %v, metadata !"round.dynamic", metadata !"fpexcept.ignore") strictfp
  %wide = call <2 x double> @llvm.experimental.constrained.fpext.v2f64.v2f32(<2 x float> %f, metadata !"fpexcept.ignore") strictfp
  br label %done
done:
  %out = phi <2 x double> [ %v, %divide ], [ %wide, %narrow ]
  ; LLVM numbers nearest 1 and toward zero 0, the other way round from RN.
  %directed = icmp ugt i32 %rn, 1
  %swapped = xor i32 %rn, 1
  %mode = select i1 %directed, i32 %rn, i32 %swapped
  call void @llvm.set.rounding(i32 %mode) strictfp
  ret <2 x double> %out
}
define internal i32 @rounding(ptr noalias %c) alwaysinline {
  %p = getelementptr i8, ptr %c, i64 684
  %fpscr = load i32, ptr %p
  %rn = and i32 %fpscr, 3
  ret i32 %rn
}
; fres or, with %root, frsqrte, which alone keeps a double. The caller still rounds the single results, which the
; slow path has made exact for it.
define internal double @estimate(ptr noalias %c, double %b, i1 %root) alwaysinline strictfp {
  %rn = call i32 @rounding(ptr %c)
  %directed = icmp ne i32 %rn, 0
  br i1 %directed, label %slow, label %fast, !prof !0
slow:
  %single = xor i1 %root, true
  %low = insertelement <2 x double> poison, double %b, i32 0
  %both = insertelement <2 x double> %low, double %b, i32 1
  %pair = call preserve_allcc <2 x double> @cold_estimate(<2 x double> %both, i32 %rn, i1 %root, i1 %single) strictfp
  %exact = extractelement <2 x double> %pair, i32 0
  ret double %exact
fast:
  br i1 %root, label %sqrt, label %divide
sqrt:
  %r = call double @llvm.experimental.constrained.sqrt.f64(double %b, metadata !"round.dynamic", metadata !"fpexcept.ignore") strictfp
  br label %divide
divide:
  %d = phi double [ %b, %fast ], [ %r, %sqrt ]
  %v = call double @llvm.experimental.constrained.fdiv.f64(double 1.0, double %d, metadata !"round.dynamic", metadata !"fpexcept.ignore") strictfp
  ret double %v
}
define internal <2 x double> @estimate_pair(ptr noalias %c, <2 x double> %b, i1 %root) alwaysinline strictfp {
  %rn = call i32 @rounding(ptr %c)
  %directed = icmp ne i32 %rn, 0
  br i1 %directed, label %slow, label %fast, !prof !0
slow:
  %exact = call preserve_allcc <2 x double> @cold_estimate(<2 x double> %b, i32 %rn, i1 %root, i1 true) strictfp
  ret <2 x double> %exact
fast:
  br i1 %root, label %sqrt, label %divide
sqrt:
  %r = call <2 x double> @llvm.experimental.constrained.sqrt.v2f64(<2 x double> %b, metadata !"round.dynamic", metadata !"fpexcept.ignore") strictfp
  br label %divide
divide:
  %d = phi <2 x double> [ %b, %fast ], [ %r, %sqrt ]
  %v = call <2 x double> @llvm.experimental.constrained.fdiv.v2f64(<2 x double> <double 1.0, double 1.0>, <2 x double> %d, metadata !"round.dynamic", metadata !"fpexcept.ignore") strictfp
  ret <2 x double> %v
}

; Quantized loads and stores. The instruction word is a constant wherever these are inlined.
define internal i32 @psq_gqr(ptr noalias %c, i32 %word) alwaysinline {
  %shift = lshr i32 %word, 12
  %gqr = and i32 %shift, 7
  %base = getelementptr i8, ptr %c, i64 652
  %p = getelementptr i32, ptr %base, i32 %gqr
  %q = load i32, ptr %p
  ret i32 %q
}
; A type from 4 up is an integer: u8, u16, s8 and s16, so bit 0 is its width and bit 1 its sign. %mask picks
; the top bit of the load type or of the store type.
define internal i1 @psq_integer(ptr noalias %c, i32 %word, i32 %mask) alwaysinline {
  %q = call i32 @psq_gqr(ptr %c, i32 %word)
  %type = and i32 %q, %mask
  %int = icmp ne i32 %type, 0
  ret i1 %int
}
; The quantized functions below take the GQR half of their direction in %q, with the type in bits 0-2 and the
; power-of-two scale, a signed six-bit number, in bits 8-13.
define internal i32 @quant_exponent(i32 %q) alwaysinline memory(none) {
  %high = shl i32 %q, 18
  %e = ashr i32 %high, 26
  ret i32 %e
}
define internal i32 @quant_next(i32 %ea, i32 %q) alwaysinline memory(none) {
  %wide = and i32 %q, 1
  %size = add i32 %wide, 1
  %next = add i32 %ea, %size
  ret i32 %next
}
; The integer at %ea times 2 to the minus scale, as the bits of a single, which holds it exactly.
define internal i32 @quant_load(ptr %mem, i32 %ea, i32 %q) alwaysinline strictfp {
  %ix = zext i32 %ea to i64
  %p = getelementptr i8, ptr %mem, i64 %ix
  %wide = and i32 %q, 1
  %sixteen = icmp ne i32 %wide, 0
  br i1 %sixteen, label %half, label %byte
byte:
  %b = load i8, ptr %p, align 1
  %bu = zext i8 %b to i32
  %bs = sext i8 %b to i32
  br label %read
half:
  %h = load i16, ptr %p, align 1
  %host = call i16 @llvm.bswap.i16(i16 %h)
  %hu = zext i16 %host to i32
  %hs = sext i16 %host to i32
  br label %read
read:
  %u = phi i32 [ %bu, %byte ], [ %hu, %half ]
  %s = phi i32 [ %bs, %byte ], [ %hs, %half ]
  %sign = and i32 %q, 2
  %signed = icmp ne i32 %sign, 0
  %n = select i1 %signed, i32 %s, i32 %u
  %f = call float @llvm.experimental.constrained.sitofp.f32.i32(i32 %n, metadata !"round.dynamic", metadata !"fpexcept.ignore") strictfp
  %e = call i32 @quant_exponent(i32 %q)
  %biased = sub i32 127, %e
  %power = shl i32 %biased, 23
  %scale = bitcast i32 %power to float
  %v = call float @llvm.experimental.constrained.fmul.f32(float %f, float %scale, metadata !"round.dynamic", metadata !"fpexcept.ignore") strictfp
  %bits = bitcast float %v to i32
  ret i32 %bits
}
; NaN stores 0, and what is left saturates at the type's bounds and truncates.
define internal void @quant_store(ptr noalias %c, ptr %mem, i32 %ea, i32 %q, double %v) alwaysinline strictfp {
  %e = call i32 @quant_exponent(i32 %q)
  %biased = add i32 %e, 1023
  %wide.biased = zext i32 %biased to i64
  %power = shl i64 %wide.biased, 52
  %scale = bitcast i64 %power to double
  %scaled = call double @llvm.experimental.constrained.fmul.f64(double %v, double %scale, metadata !"round.dynamic", metadata !"fpexcept.ignore") strictfp
  %wide = and i32 %q, 1
  %sixteen = icmp ne i32 %wide, 0
  %sign = and i32 %q, 2
  %signed = icmp ne i32 %sign, 0
  %max.u = select i1 %sixteen, double 65535.0, double 255.0
  %max.s = select i1 %sixteen, double 32767.0, double 127.0
  %max = select i1 %signed, double %max.s, double %max.u
  %min.s = select i1 %sixteen, double -32768.0, double -128.0
  %min = select i1 %signed, double %min.s, double 0.0
  %nan = fcmp uno double %scaled, %scaled
  %number = select i1 %nan, double 0.0, double %scaled
  %under = fcmp olt double %number, %min
  %floor = select i1 %under, double %min, double %number
  %over = fcmp ogt double %floor, %max
  %clamped = select i1 %over, double %max, double %floor
  %n = call i32 @llvm.experimental.constrained.fptosi.i32.f64(double %clamped, metadata !"fpexcept.ignore") strictfp
  %out = zext i32 %n to i64
  %width = select i1 %sixteen, i32 16, i32 8
  call void @ir_store(ptr %c, ptr %mem, i32 %ea, i64 %out, i32 %width, i1 true) strictfp
  ret void
}
; Both lanes of an integer load as singles. With %one set, only the first is read.
define internal preserve_allcc <2 x i32> @cold_psq_load(ptr %mem, i32 %ea, i32 %q, i1 %one) cold noinline strictfp "target-features"="-vzeroupper" {
  %first = call i32 @quant_load(ptr %mem, i32 %ea, i32 %q) strictfp
  %low = insertelement <2 x i32> poison, i32 %first, i32 0
  br i1 %one, label %single, label %pair
single:
  ret <2 x i32> %low
pair:
  %next = call i32 @quant_next(i32 %ea, i32 %q)
  %second = call i32 @quant_load(ptr %mem, i32 %next, i32 %q) strictfp
  %both = insertelement <2 x i32> %low, i32 %second, i32 1
  ret <2 x i32> %both
}
; The singles that the lanes get. Only the first one counts when W is set.
define internal <2 x i32> @psq_load(ptr noalias %c, ptr %mem, i32 %ea, i32 %word) alwaysinline strictfp {
  %w = and i32 %word, 32768
  %one = icmp ne i32 %w, 0
  %int = call i1 @psq_integer(ptr %c, i32 %word, i32 262144)
  br i1 %int, label %slow, label %fast, !prof !0
slow:
  %q = call i32 @psq_gqr(ptr %c, i32 %word)
  %half = lshr i32 %q, 16
  %converted = call preserve_allcc <2 x i32> @cold_psq_load(ptr %mem, i32 %ea, i32 %half, i1 %one) strictfp
  ret <2 x i32> %converted
fast:
  %ix = zext i32 %ea to i64
  %p = getelementptr i8, ptr %mem, i64 %ix
  br i1 %one, label %single, label %pair
single:
  %raw = load i32, ptr %p, align 1
  %be = call i32 @llvm.bswap.i32(i32 %raw)
  %low = insertelement <2 x i32> poison, i32 %be, i32 0
  ret <2 x i32> %low
pair:
  %wrap = icmp ugt i32 %ea, -8
  br i1 %wrap, label %pair_wrap, label %pair_fast, !prof !0
pair_wrap:
  %r0 = call i32 @load_be32_wrap(ptr %mem, i32 %ea)
  %ea1 = add i32 %ea, 4
  %r1 = call i32 @load_be32_wrap(ptr %mem, i32 %ea1)
  %w0 = insertelement <2 x i32> poison, i32 %r0, i32 0
  %w1 = insertelement <2 x i32> %w0, i32 %r1, i32 1
  ret <2 x i32> %w1
pair_fast:
  %both = load <2 x i32>, ptr %p, align 1
  %bits = call <2 x i32> @llvm.bswap.v2i32(<2 x i32> %both)
  ret <2 x i32> %bits
}
define internal i32 @load_be32_wrap(ptr %mem, i32 %ea) noinline cold {
  %i0 = zext i32 %ea to i64
  %p0 = getelementptr i8, ptr %mem, i64 %i0
  %b0 = load i8, ptr %p0, align 1
  %z0 = zext i8 %b0 to i32
  %s0 = shl i32 %z0, 24
  %a1 = add i32 %ea, 1
  %i1 = zext i32 %a1 to i64
  %p1 = getelementptr i8, ptr %mem, i64 %i1
  %b1 = load i8, ptr %p1, align 1
  %z1 = zext i8 %b1 to i32
  %s1 = shl i32 %z1, 16
  %a2 = add i32 %ea, 2
  %i2 = zext i32 %a2 to i64
  %p2 = getelementptr i8, ptr %mem, i64 %i2
  %b2 = load i8, ptr %p2, align 1
  %z2 = zext i8 %b2 to i32
  %s2 = shl i32 %z2, 8
  %a3 = add i32 %ea, 3
  %i3 = zext i32 %a3 to i64
  %p3 = getelementptr i8, ptr %mem, i64 %i3
  %b3 = load i8, ptr %p3, align 1
  %z3 = zext i8 %b3 to i32
  %o0 = or i32 %s0, %s1
  %o1 = or i32 %s2, %z3
  %res = or i32 %o0, %o1
  ret i32 %res
}
; Integers, the gather pipe, per-core addresses and values that are not singles.
define internal void @psq_store_any(ptr noalias %c, ptr %mem, i32 %raw, double %v0, double %v1, i32 %word, i1 %stack) alwaysinline strictfp {
  %core = call i32 @ir_core(ptr %c, i32 %raw)
  %ea = select i1 %stack, i32 %raw, i32 %core
  %w = and i32 %word, 32768
  %one = icmp ne i32 %w, 0
  %int = call i1 @psq_integer(ptr %c, i32 %word, i32 4)
  br i1 %int, label %quantize, label %first
quantize:
  %q = call i32 @psq_gqr(ptr %c, i32 %word)
  call void @quant_store(ptr %c, ptr %mem, i32 %ea, i32 %q, double %v0) strictfp
  br i1 %one, label %done, label %quantize.second
quantize.second:
  %next.q = call i32 @quant_next(i32 %ea, i32 %q)
  call void @quant_store(ptr %c, ptr %mem, i32 %next.q, i32 %q, double %v1) strictfp
  ret void
first:
  call void @psq_write(ptr %c, ptr %mem, i32 %ea, double %v0) strictfp
  br i1 %one, label %done, label %second
second:
  %next = add i32 %ea, 4
  call void @psq_write(ptr %c, ptr %mem, i32 %next, double %v1) strictfp
  ret void
done:
  ret void
}
define internal preserve_allcc void @cold_psq_store(ptr noalias %c, i32 %ea, double %v0, double %v1, i32 %word, i1 %stack) cold noinline strictfp "target-features"="-vzeroupper" {
  %mem = load ptr, ptr @ir_mem_base
  call void @psq_store_any(ptr %c, ptr %mem, i32 %ea, double %v0, double %v1, i32 %word, i1 %stack) strictfp
  ret void
}
; %bits are the singles in %v. %slow says that they are not, or that the address may need more than a plain store.
define internal void @psq_store_pair(ptr noalias %c, ptr %mem, i32 %ea, <2 x double> %v, <2 x i32> %bits, i32 %word, i1 %slow, i1 %stack, i1 %cold) alwaysinline strictfp {
  %int = call i1 @psq_integer(ptr %c, i32 %word, i32 4)
  %wrap = icmp ugt i32 %ea, -8
  %slow_addr = or i1 %slow, %wrap
  %any = or i1 %int, %slow_addr
  br i1 %any, label %general, label %fast, !prof !0
general:
  %v0 = extractelement <2 x double> %v, i32 0
  %v1 = extractelement <2 x double> %v, i32 1
  br i1 %cold, label %outline, label %inline
outline:
  call preserve_allcc void @cold_psq_store(ptr %c, i32 %ea, double %v0, double %v1, i32 %word, i1 %stack) strictfp
  ret void
inline:
  call void @psq_store_any(ptr %c, ptr %mem, i32 %ea, double %v0, double %v1, i32 %word, i1 %stack) strictfp
  ret void
fast:
  %tiny = call <2 x i1> @denormal_pair(<2 x i32> %bits)
  %out = select <2 x i1> %tiny, <2 x i32> zeroinitializer, <2 x i32> %bits
  %be = call <2 x i32> @llvm.bswap.v2i32(<2 x i32> %out)
  %ix = zext i32 %ea to i64
  %p = getelementptr i8, ptr %mem, i64 %ix
  store <2 x i32> %be, ptr %p, align 1
  ret void
}
; The same for W set. %out is what to store, from @psq_single or @psq_flush.
define internal void @psq_store_one(ptr noalias %c, ptr %mem, i32 %ea, double %v, i32 %out, i32 %word, i1 %slow, i1 %stack, i1 %cold) alwaysinline strictfp {
  %int = call i1 @psq_integer(ptr %c, i32 %word, i32 4)
  %any = or i1 %int, %slow
  br i1 %any, label %general, label %fast, !prof !0
general:
  br i1 %cold, label %outline, label %inline
outline:
  call preserve_allcc void @cold_psq_store(ptr %c, i32 %ea, double %v, double 0.0, i32 %word, i1 %stack) strictfp
  ret void
inline:
  call void @psq_store_any(ptr %c, ptr %mem, i32 %ea, double %v, double 0.0, i32 %word, i1 %stack) strictfp
  ret void
fast:
  %be = call i32 @llvm.bswap.i32(i32 %out)
  %ix = zext i32 %ea to i64
  %p = getelementptr i8, ptr %mem, i64 %ix
  store i32 %be, ptr %p, align 1
  ret void
}

; Arithmetic on values that are already singles. For these, one float operation gives the bits of the same operation
; on doubles followed by a rounding to single, in every rounding mode. A fused one rounds once, as the console does,
; where the detour through double rounds twice. Operands that are no singles, or that FPCR.FZ would flush, take the
; cold functions. llvm_arithmetic.ll has both for the plain operations.
; Whether a double is no single. ARM64 compares the bits, because FPCR.FZ makes a denormal double equal to zero.
define internal i1 @changed(double %v, float %f) alwaysinline strictfp memory(inaccessiblemem: read) {
  %back = call double @llvm.experimental.constrained.fpext.f64.f32(float %f, metadata !"fpexcept.ignore") strictfp
  %arm64 = load i1, ptr @arm64
  br i1 %arm64, label %bits, label %numbers
bits:
  %v.bits = bitcast double %v to i64
  %back.bits = bitcast double %back to i64
  %other = icmp ne i64 %v.bits, %back.bits
  ret i1 %other
numbers:
  %differs = fcmp one double %back, %v
  ret i1 %differs
}
; A double as a single, and whether that changed it.
define internal {float,i1} @narrowed(double %v) alwaysinline strictfp memory(inaccessiblemem: read) {
  %f = call float @llvm.experimental.constrained.fptrunc.f32.f64(double %v, metadata !"round.dynamic", metadata !"fpexcept.ignore") strictfp
  %changed = call i1 @changed(double %v, float %f) strictfp
  %single = insertvalue {float,i1} poison, float %f, 0
  %result = insertvalue {float,i1} %single, i1 %changed, 1
  ret {float,i1} %result
}
define internal i1 @changed_pair(<2 x double> %v, <2 x float> %f) alwaysinline strictfp memory(inaccessiblemem: read) {
  %back = call <2 x double> @llvm.experimental.constrained.fpext.v2f64.v2f32(<2 x float> %f, metadata !"fpexcept.ignore") strictfp
  %arm64 = load i1, ptr @arm64
  %v.bits = bitcast <2 x double> %v to <2 x i64>
  %back.bits = bitcast <2 x double> %back to <2 x i64>
  %other = icmp ne <2 x i64> %v.bits, %back.bits
  %differ = fcmp one <2 x double> %back, %v
  %lanes = select i1 %arm64, <2 x i1> %other, <2 x i1> %differ
  %differs = call i1 @either(<2 x i1> %lanes)
  ret i1 %differs
}
declare float @llvm.experimental.constrained.fadd.f32(float,float,metadata,metadata)
declare float @llvm.experimental.constrained.fsub.f32(float,float,metadata,metadata)
declare float @llvm.experimental.constrained.fdiv.f32(float,float,metadata,metadata)
declare float @llvm.experimental.constrained.fma.f32(float,float,float,metadata,metadata)
declare <2 x float> @llvm.experimental.constrained.fma.v2f32(<2 x float>,<2 x float>,<2 x float>,metadata,metadata)
declare <4 x float> @llvm.experimental.constrained.fma.v4f32(<4 x float>,<4 x float>,<4 x float>,metadata,metadata)
declare float @llvm.arithmetic.fence.f32(float)
declare <2 x float> @llvm.arithmetic.fence.v2f32(<2 x float>)
declare float @llvm.fabs.f32(float)
; Only ARM64 flushes operands, and the result of an operation is no denormal while it does.
define internal i1 @flushes(float %f) alwaysinline memory(none) {
  %arm64 = load i1, ptr @arm64
  br i1 %arm64, label %check, label %never
check:
  %bits = bitcast float %f to i32
  %mag = and i32 %bits, 2147483647
  %below = sub i32 %mag, 1
  %tiny = icmp ult i32 %below, 8388607
  ret i1 %tiny
never:
  ret i1 false
}
; `extend` and `extend_pair` for code that rarely runs: shorter, without a way around the cold call.
define internal double @extend_rare(float %f) alwaysinline strictfp memory(none) {
  %arm64 = load i1, ptr @arm64
  br i1 %arm64, label %exact, label %plain
exact:
  %v = call preserve_allcc double @cold_widen(float %f) strictfp
  ret double %v
plain:
  %wide = call double @llvm.experimental.constrained.fpext.f64.f32(float %f, metadata !"fpexcept.ignore") strictfp
  ret double %wide
}
define internal <2 x double> @extend_rare_pair(<2 x float> %f) alwaysinline strictfp memory(none) {
  %arm64 = load i1, ptr @arm64
  br i1 %arm64, label %exact, label %plain
exact:
  %v = call preserve_allcc <2 x double> @cold_widen_pair(<2 x float> %f) strictfp
  ret <2 x double> %v
plain:
  %wide = call <2 x double> @llvm.experimental.constrained.fpext.v2f64.v2f32(<2 x float> %f, metadata !"fpexcept.ignore") strictfp
  ret <2 x double> %wide
}
; a * b + c rounded once to single. Rounding the double result to odd keeps what the second rounding has to know:
; where the results rounded down and up differ, one of the two has an odd last bit.
define internal preserve_allcc <2 x float> @cold_fused(ptr noalias %c, <2 x double> %a, <2 x double> %b, <2 x double> %d) cold noinline strictfp "target-features"="-vzeroupper" {
  %rn = call i32 @rounding(ptr %c)
  %near = call <2 x double> @llvm.experimental.constrained.fma.v2f64(<2 x double> %a, <2 x double> %b, <2 x double> %d, metadata !"round.dynamic", metadata !"fpexcept.ignore") strictfp
  call void @llvm.set.rounding(i32 3) strictfp
  %down = call <2 x double> @llvm.experimental.constrained.fma.v2f64(<2 x double> %a, <2 x double> %b, <2 x double> %d, metadata !"round.dynamic", metadata !"fpexcept.ignore") strictfp
  call void @llvm.set.rounding(i32 2) strictfp
  %up = call <2 x double> @llvm.experimental.constrained.fma.v2f64(<2 x double> %a, <2 x double> %b, <2 x double> %d, metadata !"round.dynamic", metadata !"fpexcept.ignore") strictfp
  %down.bits = bitcast <2 x double> %down to <2 x i64>
  %last = and <2 x i64> %down.bits, <i64 1, i64 1>
  %odd = icmp ne <2 x i64> %last, zeroinitializer
  %inexact = select <2 x i1> %odd, <2 x double> %down, <2 x double> %up
  ; The mode decides the sign of an exact zero.
  %exact = fcmp oeq <2 x double> %down, %up
  %v = select <2 x i1> %exact, <2 x double> %near, <2 x double> %inexact
  ; PowerPC numbers the modes nearest, zero, up, down, and LLVM zero, nearest, up, down.
  %swap = icmp ult i32 %rn, 2
  %other = xor i32 %rn, 1
  %mode = select i1 %swap, i32 %other, i32 %rn
  call void @llvm.set.rounding(i32 %mode) strictfp
  %f = call <2 x float> @llvm.experimental.constrained.fptrunc.v2f32.v2f64(<2 x double> %v, metadata !"round.dynamic", metadata !"fpexcept.ignore") strictfp
  ret <2 x float> %f
}
; The same for operands that may be any doubles. Rounding twice goes wrong only if the first result is halfway between
; two singles, or so small that a single has fewer bits for it or none. 2^-126 itself may stand for less.
define internal float @fused_single(ptr noalias %c, double %a, double %b, double %d) alwaysinline strictfp {
  %v = call double @llvm.experimental.constrained.fma.f64(double %a, double %b, double %d, metadata !"round.dynamic", metadata !"fpexcept.ignore") strictfp
  %bits = bitcast double %v to i64
  %rest = and i64 %bits, 536870911
  %half = icmp eq i64 %rest, 268435456
  %mag = and i64 %bits, 9223372036854775807
  %below = sub i64 %mag, 1
  %tiny = icmp ult i64 %below, 4039728865751334912
  %twice = or i1 %half, %tiny
  br i1 %twice, label %slow, label %fast, !prof !0
slow:
  %a.pair = insertelement <2 x double> zeroinitializer, double %a, i32 0
  %b.pair = insertelement <2 x double> zeroinitializer, double %b, i32 0
  %d.pair = insertelement <2 x double> zeroinitializer, double %d, i32 0
  %both = call preserve_allcc <2 x float> @cold_fused(ptr %c, <2 x double> %a.pair, <2 x double> %b.pair, <2 x double> %d.pair) strictfp
  %exact = extractelement <2 x float> %both, i32 0
  ret float %exact
fast:
  %f = call float @llvm.experimental.constrained.fptrunc.f32.f64(double %v, metadata !"round.dynamic", metadata !"fpexcept.ignore") strictfp
  ret float %f
}
define internal <2 x float> @fused_single_pair(ptr noalias %c, <2 x double> %a, <2 x double> %b, <2 x double> %d) alwaysinline strictfp {
  %v = call <2 x double> @llvm.experimental.constrained.fma.v2f64(<2 x double> %a, <2 x double> %b, <2 x double> %d, metadata !"round.dynamic", metadata !"fpexcept.ignore") strictfp
  %bits = bitcast <2 x double> %v to <2 x i64>
  %rest = and <2 x i64> %bits, <i64 536870911, i64 536870911>
  %half = icmp eq <2 x i64> %rest, <i64 268435456, i64 268435456>
  %mag = and <2 x i64> %bits, <i64 9223372036854775807, i64 9223372036854775807>
  %below = sub <2 x i64> %mag, <i64 1, i64 1>
  %tiny = icmp ult <2 x i64> %below, <i64 4039728865751334912, i64 4039728865751334912>
  %lanes = or <2 x i1> %half, %tiny
  %twice = call i1 @either(<2 x i1> %lanes)
  br i1 %twice, label %slow, label %fast, !prof !0
slow:
  %exact = call preserve_allcc <2 x float> @cold_fused(ptr %c, <2 x double> %a, <2 x double> %b, <2 x double> %d) strictfp
  ret <2 x float> %exact
fast:
  %f = call <2 x float> @llvm.experimental.constrained.fptrunc.v2f32.v2f64(<2 x double> %v, metadata !"round.dynamic", metadata !"fpexcept.ignore") strictfp
  ret <2 x float> %f
}
define internal preserve_allcc float @cold_fma(ptr noalias %c, double %a, double %b, double %d) cold noinline strictfp "target-features"="-vzeroupper" {
  %f = call float @fused_single(ptr %c, double %a, double %b, double %d) strictfp
  ret float %f
}
define internal preserve_allcc <2 x float> @cold_fma_pair(ptr noalias %c, <2 x double> %a, <2 x double> %b, <2 x double> %d) cold noinline strictfp "target-features"="-vzeroupper" {
  %f = call <2 x float> @fused_single_pair(ptr %c, <2 x double> %a, <2 x double> %b, <2 x double> %d) strictfp
  ret <2 x float> %f
}
define internal preserve_allcc float @cold_fma_singles(ptr noalias %c, float %a, float %b, float %d) cold noinline strictfp "target-features"="-vzeroupper" {
  %a.wide = call double @extend(float %a) strictfp
  %b.wide = call double @extend(float %b) strictfp
  %d.wide = call double @extend(float %d) strictfp
  %f = call preserve_allcc float @cold_fma(ptr %c, double %a.wide, double %b.wide, double %d.wide) strictfp
  ret float %f
}
define internal preserve_allcc <2 x float> @cold_fma_pair_singles(ptr noalias %c, <2 x float> %a, <2 x float> %b, <2 x float> %d) cold noinline strictfp "target-features"="-vzeroupper" {
  %a.wide = call <2 x double> @extend_pair(<2 x float> %a) strictfp
  %b.wide = call <2 x double> @extend_pair(<2 x float> %b) strictfp
  %d.wide = call <2 x double> @extend_pair(<2 x float> %d) strictfp
  %f = call preserve_allcc <2 x float> @cold_fma_pair(ptr %c, <2 x double> %a.wide, <2 x double> %b.wide, <2 x double> %d.wide) strictfp
  ret <2 x float> %f
}
; The fence keeps a later negation out of the operation, which rounds first.
define internal float @single_fma(ptr noalias %c, float %a, float %b, float %d) alwaysinline strictfp {
  %v = call float @llvm.experimental.constrained.fma.f32(float %a, float %b, float %d, metadata !"round.dynamic", metadata !"fpexcept.ignore") strictfp
  %arm64 = load i1, ptr @arm64
  br i1 %arm64, label %fence, label %done
fence:
  %fenced = call float @llvm.arithmetic.fence.f32(float %v) strictfp
  ret float %fenced
done:
  ret float %v
}
define internal <2 x float> @single_fma_pair(ptr noalias %c, <2 x float> %a, <2 x float> %b, <2 x float> %d) alwaysinline strictfp {
  %arm64 = load i1, ptr @arm64
  br i1 %arm64, label %two, label %four
two:
  %v = call <2 x float> @llvm.experimental.constrained.fma.v2f32(<2 x float> %a, <2 x float> %b, <2 x float> %d, metadata !"round.dynamic", metadata !"fpexcept.ignore") strictfp
  br label %done
four:
  %a4 = shufflevector <2 x float> %a, <2 x float> poison, <4 x i32> <i32 0, i32 1, i32 poison, i32 poison>
  %b4 = shufflevector <2 x float> %b, <2 x float> poison, <4 x i32> <i32 0, i32 1, i32 poison, i32 poison>
  %d4 = shufflevector <2 x float> %d, <2 x float> poison, <4 x i32> <i32 0, i32 1, i32 poison, i32 poison>
  %v4 = call <4 x float> @llvm.experimental.constrained.fma.v4f32(<4 x float> %a4, <4 x float> %b4, <4 x float> %d4, metadata !"round.dynamic", metadata !"fpexcept.ignore") strictfp
  %low = shufflevector <4 x float> %v4, <4 x float> poison, <2 x i32> <i32 0, i32 1>
  br label %done
done:
  %result = phi <2 x float> [ %v, %two ], [ %low, %four ]
  %fenced = call <2 x float> @llvm.arithmetic.fence.v2f32(<2 x float> %result) strictfp
  ret <2 x float> %fenced
}
; fdivs, which sets FPSCR[ZX] as ir_div does.
define internal preserve_allcc float @cold_divide(ptr noalias %c, double %a, double %b) cold noinline strictfp "target-features"="-vzeroupper" {
  %v = call double @ir_div(ptr %c, double %a, double %b) strictfp
  %f = call float @llvm.experimental.constrained.fptrunc.f32.f64(double %v, metadata !"round.dynamic", metadata !"fpexcept.ignore") strictfp
  ret float %f
}
define internal preserve_allcc float @cold_divide_singles(ptr noalias %c, float %a, float %b) cold noinline strictfp "target-features"="-vzeroupper" {
  %a.wide = call double @extend(float %a) strictfp
  %b.wide = call double @extend(float %b) strictfp
  %f = call preserve_allcc float @cold_divide(ptr %c, double %a.wide, double %b.wide) strictfp
  ret float %f
}
define internal float @single_divide(ptr noalias %c, float %a, float %b) alwaysinline strictfp {
  %b.bits = bitcast float %b to i32
  %b.mag = shl i32 %b.bits, 1
  %zero = icmp eq i32 %b.mag, 0
  br i1 %zero, label %check, label %divide, !prof !0
check:
  %a.bits = bitcast float %a to i32
  %a.mag = shl i32 %a.bits, 1
  %below = sub i32 %a.mag, 1
  %raises = icmp ult i32 %below, -16777217
  br i1 %raises, label %raise, label %divide
raise:
  call void @ir_zero_divide(ptr %c) strictfp
  br label %divide
divide:
  %v = call float @llvm.experimental.constrained.fdiv.f32(float %a, float %b, metadata !"round.dynamic", metadata !"fpexcept.ignore") strictfp
  ret float %v
}
; The comparisons take the doubles where the processor would compare a denormal as zero.
define internal preserve_allcc i32 @cold_compare(ptr noalias %c, float %a, float %b) cold noinline strictfp "target-features"="-vzeroupper" {
  %a.wide = call double @extend(float %a) strictfp
  %b.wide = call double @extend(float %b) strictfp
  %cc = call i32 @ir_compare(ptr %c, double %a.wide, double %b.wide) strictfp
  ret i32 %cc
}
define internal i32 @single_compare(ptr noalias %c, float %a, float %b, i1 %denormal) alwaysinline strictfp {
  br i1 %denormal, label %slow, label %fast, !prof !0
slow:
  %exact = call preserve_allcc i32 @cold_compare(ptr %c, float %a, float %b) strictfp
  ret i32 %exact
fast:
  %lt = fcmp olt float %a, %b
  %gt = fcmp ogt float %a, %b
  %eq = fcmp oeq float %a, %b
  %eqnan = select i1 %eq, i32 2, i32 1
  %ge = select i1 %gt, i32 4, i32 %eqnan
  %cc = select i1 %lt, i32 8, i32 %ge
  %p = getelementptr i8, ptr %c, i64 684
  %old = load i32, ptr %p
  %masked = and i32 %old, -61441
  %shift = shl i32 %cc, 12
  %new = or i32 %masked, %shift
  store i32 %new, ptr %p
  ret i32 %cc
}
