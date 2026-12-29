declare void @ppc_gather_store(i32, i64, i32) cold
define internal i1 @try_gather(i32 %ea, i64 %v, i32 %size) alwaysinline {
  %offset = sub i32 %ea, 4230610944
  %hit = icmp ult i32 %offset, 393216
  br i1 %hit, label %pipe, label %ordinary, !prof !0
pipe:
  call void @ppc_gather_store(i32 %ea, i64 %v, i32 %size)
  ret i1 true
ordinary:
  ret i1 false
}
declare i32 @ppc_read_pipe_status(i32)
define internal i32 @gather_status(ptr %c) alwaysinline {
  %p = getelementptr i8, ptr %c, i64 688
  %core = load i32, ptr %p
  %status = call i32 @ppc_read_pipe_status(i32 %core)
  ret i32 %status
}
