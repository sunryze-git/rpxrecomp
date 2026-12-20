declare hidden double @ir_nan(i32) cold
declare hidden i32 @ir_cut(double) cold
declare hidden double @ir_convert(double, i32)
declare hidden void @ir_fpscr(ptr, i32, i32, i32)
declare hidden i32 @ir_core(ptr, i32) cold
declare hidden void @ir_store(ptr, i32, i64, i32, i32) cold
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

define internal double @widen(i32 %bits) alwaysinline strictfp {
  %mag = and i32 %bits, 2147483647
  %nan = icmp ugt i32 %mag, 2139095040
  br i1 %nan, label %slow, label %fast, !prof !0
slow:
  %exact = call double @ir_nan(i32 %bits) strictfp
  ret double %exact
fast:
  %f = bitcast i32 %bits to float
  %v = call double @llvm.experimental.constrained.fpext.f64.f32(float %f, metadata !"fpexcept.strict") strictfp
  ret double %v
}
define internal i32 @cut(double %v) alwaysinline strictfp {
  %f = call float @llvm.experimental.constrained.fptrunc.f32.f64(double %v, metadata !"round.dynamic", metadata !"fpexcept.strict") strictfp
  %back = call double @llvm.experimental.constrained.fpext.f64.f32(float %f, metadata !"fpexcept.strict") strictfp
  %loss = fcmp une double %back, %v
  br i1 %loss, label %slow, label %fast, !prof !0
slow:
  %exact = call i32 @ir_cut(double %v) strictfp
  ret i32 %exact
fast:
  %bits = bitcast float %f to i32
  ret i32 %bits
}
declare hidden i32 @ir_reserve(ptr, i32)
declare hidden void @ir_conditional(ptr, i32, i32)
declare hidden ptr @ir_lookup(i32)
@ir_mem_base = external hidden constant ptr
declare {i32,i1} @llvm.sadd.with.overflow.i32(i32,i32)
declare {i32,i1} @llvm.ssub.with.overflow.i32(i32,i32)
declare {i32,i1} @llvm.smul.with.overflow.i32(i32,i32)
