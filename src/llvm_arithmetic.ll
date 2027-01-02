; What `header` adds to llvm_helpers.ll once for each of the operations fadd, fsub, fmul and fdiv, in place of OP.
declare <2 x float> @llvm.experimental.constrained.OP.v2f32(<2 x float>,<2 x float>,metadata,metadata)
declare <4 x float> @llvm.experimental.constrained.OP.v4f32(<4 x float>,<4 x float>,metadata,metadata)
define internal preserve_allcc float @cold_OP(ptr noalias %c, double %a, double %b) cold noinline strictfp memory(inaccessiblemem: read) "target-features"="-vzeroupper" {
  %v = call double @llvm.experimental.constrained.OP.f64(double %a, double %b, metadata !"round.dynamic", metadata !"fpexcept.ignore") strictfp
  %f = call float @llvm.experimental.constrained.fptrunc.f32.f64(double %v, metadata !"round.dynamic", metadata !"fpexcept.ignore") strictfp
  ret float %f
}
define internal preserve_allcc <2 x float> @cold_OP_pair(ptr noalias %c, <2 x double> %a, <2 x double> %b) cold noinline strictfp memory(inaccessiblemem: read) "target-features"="-vzeroupper" {
  %v = call <2 x double> @llvm.experimental.constrained.OP.v2f64(<2 x double> %a, <2 x double> %b, metadata !"round.dynamic", metadata !"fpexcept.ignore") strictfp
  %f = call <2 x float> @llvm.experimental.constrained.fptrunc.v2f32.v2f64(<2 x double> %v, metadata !"round.dynamic", metadata !"fpexcept.ignore") strictfp
  ret <2 x float> %f
}
; For singles that `flushes` is true for.
define internal preserve_allcc float @cold_OP_singles(ptr noalias %c, float %a, float %b) cold noinline strictfp memory(inaccessiblemem: read) "target-features"="-vzeroupper" {
  %a.wide = call double @extend(float %a) strictfp
  %b.wide = call double @extend(float %b) strictfp
  %v = call preserve_allcc float @cold_OP(ptr %c, double %a.wide, double %b.wide) strictfp
  ret float %v
}
define internal preserve_allcc <2 x float> @cold_OP_pair_singles(ptr noalias %c, <2 x float> %a, <2 x float> %b) cold noinline strictfp memory(inaccessiblemem: read) "target-features"="-vzeroupper" {
  %a.wide = call <2 x double> @extend_pair(<2 x float> %a) strictfp
  %b.wide = call <2 x double> @extend_pair(<2 x float> %b) strictfp
  %v = call preserve_allcc <2 x float> @cold_OP_pair(ptr %c, <2 x double> %a.wide, <2 x double> %b.wide) strictfp
  ret <2 x float> %v
}
define internal float @single_OP(ptr noalias %c, float %a, float %b) alwaysinline strictfp memory(inaccessiblemem: read) {
  %v = call float @llvm.experimental.constrained.OP.f32(float %a, float %b, metadata !"round.dynamic", metadata !"fpexcept.ignore") strictfp
  ret float %v
}
define internal <2 x float> @single_OP_pair(ptr noalias %c, <2 x float> %a, <2 x float> %b) alwaysinline strictfp memory(inaccessiblemem: read) {
  %arm64 = load i1, ptr @arm64
  br i1 %arm64, label %two, label %four
two:
  %v = call <2 x float> @llvm.experimental.constrained.OP.v2f32(<2 x float> %a, <2 x float> %b, metadata !"round.dynamic", metadata !"fpexcept.ignore") strictfp
  ret <2 x float> %v
; LLVM splits two lanes into scalars on x86-64, and four it does not.
four:
  %a4 = shufflevector <2 x float> %a, <2 x float> poison, <4 x i32> <i32 0, i32 1, i32 poison, i32 poison>
  %b4 = shufflevector <2 x float> %b, <2 x float> poison, <4 x i32> <i32 0, i32 1, i32 poison, i32 poison>
  %v4 = call <4 x float> @llvm.experimental.constrained.OP.v4f32(<4 x float> %a4, <4 x float> %b4, metadata !"round.dynamic", metadata !"fpexcept.ignore") strictfp
  %low = shufflevector <4 x float> %v4, <4 x float> poison, <2 x i32> <i32 0, i32 1>
  ret <2 x float> %low
}
