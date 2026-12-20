declare hidden double @ir_nan(i32) cold memory(none)
declare hidden i32 @ir_cut(double) cold memory(none)
declare hidden double @ir_convert(double, i32)
declare hidden void @ir_fpscr(ptr, i32, i32, i32)
declare hidden i32 @ir_core(ptr captures(none) readonly, i32) cold memory(argmem: read)
declare hidden void @ir_store(ptr captures(none) readonly, i32, i64, i32, i32) cold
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

define internal double @widen(i32 %bits) alwaysinline strictfp memory(none) {
  %mag = and i32 %bits, 2147483647
  %nan = icmp ugt i32 %mag, 2139095040
  br i1 %nan, label %slow, label %fast, !prof !0
slow:
  %exact = call preserve_allcc double @cold_nan(i32 %bits) strictfp
  ret double %exact
fast:
  %f = bitcast i32 %bits to float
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
declare hidden i32 @ir_reserve(ptr, i32)
declare hidden void @ir_conditional(ptr, i32, i32)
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
declare double @llvm.fabs.f64(double)
declare i32 @llvm.ctlz.i32(i32,i1)
declare hidden double @ir_div(ptr, double, double)
declare hidden i32 @ir_compare(ptr, double, double)
declare hidden void @ir_quant(ptr, i32, i32)
declare hidden void @ir_multiple(ptr, i32, i32, i32) cold
declare hidden void @ir_spin() cold

; Save live caller registers only when the exceptional path is actually taken.
define internal preserve_allcc double @cold_nan(i32 %bits) cold noinline strictfp memory(none) {
  %v = call double @ir_nan(i32 %bits) strictfp
  ret double %v
}
define internal preserve_allcc i32 @cold_cut(double %v) cold noinline strictfp memory(none) {
  %bits = call i32 @ir_cut(double %v) strictfp
  ret i32 %bits
}
define internal preserve_allcc i32 @cold_core(ptr %c, i32 %ea) cold noinline strictfp memory(argmem: read) {
  %mapped = call i32 @ir_core(ptr %c, i32 %ea) strictfp
  ret i32 %mapped
}
define internal preserve_allcc void @cold_store(ptr %c, i32 %ea, i64 %v, i32 %width, i32 %stack) cold noinline strictfp {
  call void @ir_store(ptr %c, i32 %ea, i64 %v, i32 %width, i32 %stack) strictfp
  ret void
}
