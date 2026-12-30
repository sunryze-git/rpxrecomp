
; The generated store and pipe status, for kernel_test to call. Appended to llvm_helpers.ll and llvm_gather.ll.
define void @generated_gather_store(ptr %c, i32 %ea, i64 %v, i32 %width) {
  call void @ir_store(ptr %c, ptr null, i32 %ea, i64 %v, i32 %width, i1 true)
  ret void
}
define i32 @generated_gather_status(ptr %c) {
  %status = call i32 @gather_status(ptr %c)
  ret i32 %status
}
