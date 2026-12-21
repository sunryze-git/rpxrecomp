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
