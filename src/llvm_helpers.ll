declare hidden double @ir_nan(i32) cold memory(none)
declare hidden i32 @ir_cut(double) cold memory(none)
declare hidden void @ir_fpscr(ptr, i32, i32, i32)
declare void @ppc_interrupt(ptr, i32) cold
declare i32 @llvm.fshl.i32(i32,i32,i32)
declare i16 @llvm.bswap.i16(i16)
declare i32 @llvm.bswap.i32(i32)
declare i64 @llvm.bswap.i64(i64)
declare double @llvm.experimental.constrained.fadd.f64(double,double,metadata,metadata)
declare double @llvm.experimental.constrained.fsub.f64(double,double,metadata,metadata)
declare double @llvm.experimental.constrained.fmul.f64(double,double,metadata,metadata)
declare float @llvm.experimental.constrained.fptrunc.f32.f64(double,metadata,metadata)
declare double @llvm.experimental.constrained.fpext.f64.f32(float,metadata)
!0 = !{!"branch_weights", i32 1, i32 2000}
; What the summary overflow, overflow and carry bytes can hold, and a condition field.
!1 = !{i8 0, i8 2}
!2 = !{i8 0, i8 16}

; recomp.mk makes this true when it compiles for ARM64.
@arm64 = internal unnamed_addr constant i1 false

; Single to double without keeping a signaling NaN, for a value that only arithmetic reads. FPCR.FZ flushes
; denormal inputs too, so ARM64 widens them with integers (f32_load_ in ppc.h).
define internal double @extend(i32 %bits) alwaysinline strictfp memory(none) {
  %arm64 = load i1, ptr @arm64
  br i1 %arm64, label %check, label %fast
check:
  %mag = and i32 %bits, 2147483647
  %below = sub i32 %mag, 1
  %denormal = icmp ult i32 %below, 8388607
  br i1 %denormal, label %slow, label %fast, !prof !0
slow:
  %exact = call preserve_allcc double @cold_denormal(i32 %bits) strictfp
  ret double %exact
fast:
  %f = bitcast i32 %bits to float
  %v = call double @llvm.experimental.constrained.fpext.f64.f32(float %f, metadata !"fpexcept.ignore") strictfp
  ret double %v
}
define internal double @widen(i32 %bits) alwaysinline strictfp memory(none) {
  %mag = and i32 %bits, 2147483647
  %nan = icmp ugt i32 %mag, 2139095040
  br i1 %nan, label %slow, label %fast, !prof !0
slow:
  %exact = call preserve_allcc double @cold_nan(i32 %bits) strictfp
  ret double %exact
fast:
  %v = call double @extend(i32 %bits) strictfp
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
define internal double @fused(double %a, double %b, double %c) alwaysinline strictfp memory(none) {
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
declare hidden void @ir_multiple(ptr, i32, i32, i32) cold
declare hidden void @ir_spin() cold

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
; ppc_core_ea in ppc.h. The core is 0 to 3, so the remap is a single add.
define internal i32 @ir_core(ptr noalias %c, i32 %ea) alwaysinline memory(argmem: read) {
  %high = icmp uge i32 %ea, -256
  br i1 %high, label %map, label %normal, !prof !0
map:
  %p = getelementptr i8, ptr %c, i64 688
  %n = load i32, ptr %p
  %shift = shl i32 %n, 8
  %delta = add i32 %shift, -768
  %result = add i32 %ea, %delta
  ret i32 %result
normal:
  ret i32 %ea
}

; The caller passes constant widths. The two PSQ lanes each get their own check.
define internal void @ir_store(ptr noalias %c, ptr %mem, i32 %ea, i64 %v, i32 %width, i1 %mapped) alwaysinline {
  %size = lshr i32 %width, 3
  %gather = call i1 @try_gather(i32 %ea, i64 %v, i32 %size)
  br i1 %gather, label %done, label %ordinary, !prof !0
ordinary:
  %core = call i32 @ir_core(ptr %c, i32 %ea)
  %addr = select i1 %mapped, i32 %ea, i32 %core
  %ix = zext i32 %addr to i64
  %p = getelementptr i8, ptr %mem, i64 %ix
  switch i32 %width, label %word [i32 8, label %byte i32 16, label %half i32 64, label %double]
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
done:
  ret void
}

declare double @llvm.experimental.constrained.nearbyint.f64(double,metadata,metadata)
declare double @llvm.experimental.constrained.fdiv.f64(double,double,metadata,metadata)
declare hidden void @ir_zero_divide(ptr) cold

define internal double @ir_convert(double %v, i32 %truncate) alwaysinline strictfp {
  %trunc = icmp ne i32 %truncate, 0
  br i1 %trunc, label %convert, label %round
round:
  %rounded = call double @llvm.experimental.constrained.nearbyint.f64(double %v, metadata !"round.dynamic", metadata !"fpexcept.ignore") strictfp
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

define internal double @ir_div(ptr noalias %c, double %a, double %b) alwaysinline strictfp {
  %zero = fcmp oeq double %b, 0.0
  br i1 %zero, label %check, label %divide, !prof !0
check:
  %mag = call double @llvm.fabs.f64(double %a)
  %finite = fcmp olt double %mag, 0x7FF0000000000000
  %nonzero = fcmp one double %a, 0.0
  %zx = and i1 %finite, %nonzero
  br i1 %zx, label %raise, label %divide
raise:
  call void @ir_zero_divide(ptr %c) strictfp
  br label %divide
divide:
  %v = call double @llvm.experimental.constrained.fdiv.f64(double %a, double %b, metadata !"round.dynamic", metadata !"fpexcept.ignore") strictfp
  ret double %v
}

@ppc_reserve_versions = external hidden global [4096 x i32]
define internal ptr @slot(i32 %ea) alwaysinline memory(none) {
  %line = lshr i32 %ea, 5
  %index = and i32 %line, 4095
  %p = getelementptr i32, ptr @ppc_reserve_versions, i32 %index
  ret ptr %p
}
define internal i32 @ir_reserve(ptr noalias %c, ptr noalias %mem, i32 %raw) alwaysinline {
  %ea = call i32 @ir_core(ptr %c, i32 %raw)
  %addr = getelementptr i8, ptr %c, i64 692
  %version = getelementptr i8, ptr %c, i64 716
  %value = getelementptr i8, ptr %c, i64 696
  store i32 %ea, ptr %addr
  %slot = call ptr @slot(i32 %ea)
  %seq = load atomic i32, ptr %slot acquire, align 4
  store i32 %seq, ptr %version
  %offset = zext i32 %ea to i64
  %p = getelementptr i8, ptr %mem, i64 %offset
  %v = load atomic i32, ptr %p acquire, align 4
  store i32 %v, ptr %value
  %out = call i32 @llvm.bswap.i32(i32 %v)
  ret i32 %out
}
define internal i8 @ir_conditional(ptr noalias %c, ptr noalias %mem, i32 %raw, i32 %v) alwaysinline {
entry:
  %ea = call i32 @ir_core(ptr %c, i32 %raw)
  %addr = getelementptr i8, ptr %c, i64 692
  %version = getelementptr i8, ptr %c, i64 716
  %value = getelementptr i8, ptr %c, i64 696
  %saved = load i32, ptr %addr
  %seq = load i32, ptr %version
  %odd = and i32 %seq, 1
  %valid = icmp eq i32 %odd, 0
  %same = icmp eq i32 %ea, %saved
  %ok = and i1 %valid, %same
  br i1 %ok, label %check, label %done
check:
  %slot = call ptr @slot(i32 %ea)
  %current = load atomic i32, ptr %slot acquire, align 4
  %match = icmp eq i32 %seq, %current
  br i1 %match, label %try, label %done
try:
  %prev = load i32, ptr %value
  %offset = zext i32 %ea to i64
  %p = getelementptr i8, ptr %mem, i64 %offset
  %be = call i32 @llvm.bswap.i32(i32 %v)
  %pair = cmpxchg ptr %p, i32 %prev, i32 %be acq_rel monotonic, align 4
  %success = extractvalue {i32,i1} %pair, 1
  br i1 %success, label %advance, label %done
advance:
  %old = atomicrmw add ptr %slot, i32 2 release, align 4
  br label %done
done:
  %eq = phi i8 [ 0, %entry ], [ 0, %check ], [ 0, %try ], [ 2, %advance ]
  store i32 -1, ptr %addr
  ret i8 %eq
}

declare hidden void @ir_quant_int(ptr, i32, i32) cold
define internal void @psq_write(ptr noalias %c, ptr %mem, i32 %ea, double %v) alwaysinline strictfp {
  %bits = bitcast double %v to i64
  %shift = lshr i64 %bits, 52
  %exp = and i64 %shift, 2047
  %adj = sub i64 %exp, 1
  %tiny = icmp ult i64 %adj, 896
  %f = call i32 @cut(double %v) strictfp
  %out = select i1 %tiny, i32 0, i32 %f
  %wide = zext i32 %out to i64
  call void @ir_store(ptr %c, ptr %mem, i32 %ea, i64 %wide, i32 32, i1 true) strictfp
  ret void
}

define internal void @ir_quant(ptr noalias %c, ptr %mem, i32 %ea, i32 %word) alwaysinline strictfp {
  %idx = lshr i32 %word, 12
  %gqr = and i32 %idx, 7
  %base = getelementptr i8, ptr %c, i64 652
  %qp = getelementptr i32, ptr %base, i32 %gqr
  %q = load i32, ptr %qp
  %store = icmp uge i32 %word, 4026531840
  %mask = select i1 %store, i32 4, i32 262144
  %type = and i32 %q, %mask
  %int = icmp ne i32 %type, 0
  br i1 %int, label %slow, label %fast, !prof !0
slow:
  call void @ir_quant_int(ptr %c, i32 %ea, i32 %word) strictfp
  ret void
fast:
  %w = and i32 %word, 32768
  %one = icmp ne i32 %w, 0
  %d = lshr i32 %word, 21
  %reg = and i32 %d, 31
  %f = getelementptr i8, ptr %c, i64 128
  %a = getelementptr double, ptr %f, i32 %reg
  %b = getelementptr i8, ptr %a, i64 256
  br i1 %store, label %write, label %read
write:
  %v0 = load double, ptr %a
  %v1 = load double, ptr %b
  call void @psq_write(ptr %c, ptr %mem, i32 %ea, double %v0) strictfp
  br i1 %one, label %done, label %second
second:
  %next = add i32 %ea, 4
  call void @psq_write(ptr %c, ptr %mem, i32 %next, double %v1) strictfp
  ret void
read:
  %ix = zext i32 %ea to i64
  %p = getelementptr i8, ptr %mem, i64 %ix
  br i1 %one, label %single, label %pair
single:
  %raw = load i32, ptr %p, align 1
  %bits = call i32 @llvm.bswap.i32(i32 %raw)
  %v = call double @widen(i32 %bits) strictfp
  store double %v, ptr %a
  store double 1.0, ptr %b
  ret void
pair:
  %both = load i64, ptr %p, align 1
  %be = call i64 @llvm.bswap.i64(i64 %both)
  %hi = lshr i64 %be, 32
  %first = trunc i64 %hi to i32
  %last = trunc i64 %be to i32
  %x = call double @widen(i32 %first) strictfp
  %y = call double @widen(i32 %last) strictfp
  store double %x, ptr %a
  store double %y, ptr %b
  ret void
done:
  ret void
}
