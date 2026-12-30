
; The generated quantized loads and stores, for ppc_helpers_test to call. Appended to llvm_helpers.ll and
; llvm_gather.ll.
define void @generated_psq_load(ptr %c, ptr %mem, i32 %ea, i32 %word, ptr %out) strictfp {
  %v = call <2 x i32> @psq_load(ptr %c, ptr %mem, i32 %ea, i32 %word) strictfp
  store <2 x i32> %v, ptr %out
  ret void
}
define void @generated_psq_store(ptr %c, i32 %ea, double %v0, double %v1, i32 %word) strictfp {
  call preserve_allcc void @cold_psq_store(ptr %c, i32 %ea, double %v0, double %v1, i32 %word, i1 false) strictfp
  ret void
}
