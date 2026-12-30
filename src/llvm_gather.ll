declare void @ppc_gather_store(i32, i64, i32) cold
declare i32 @ppc_read_pipe_status(i32) cold
; The process's GatherPipe[3] (latte_pipe.h). ppc_support.cpp checks the offsets.
%GatherPipe = type { i32, i32, i32, ptr, i8, i8, [38 x i8] }
@ppc_gather_pipes = external hidden global ptr
define internal i1 @try_gather(i32 %ea, i64 %v, i32 %size) alwaysinline {
  %offset = sub i32 %ea, 4230610944
  %hit = icmp ult i32 %offset, 393216
  br i1 %hit, label %pipe, label %ordinary, !prof !0
pipe:
  call preserve_allcc void @gather_append(i32 %ea, i64 %v, i32 %size)
  ret i1 true
ordinary:
  ret i1 false
}
; The append of ppc_gather_store, which needs no vector register and so saves none. ppc_gather_store has the
; rest: it drops what does not fit and stops at an unmapped pipe.
define internal preserve_allcc void @gather_append(i32 %ea, i64 %v, i32 %size) noinline {
  %offset = sub i32 %ea, 4230610944
  %index = lshr i32 %offset, 17
  %pipes = load ptr, ptr @ppc_gather_pipes
  %pipe = getelementptr %GatherPipe, ptr %pipes, i32 %index
  %end.ptr = getelementptr %GatherPipe, ptr %pipe, i32 0, i32 1
  %next.ptr = getelementptr %GatherPipe, ptr %pipe, i32 0, i32 2
  %memory.ptr = getelementptr %GatherPipe, ptr %pipe, i32 0, i32 3
  %enabled.ptr = getelementptr %GatherPipe, ptr %pipe, i32 0, i32 4
  %base = load i32, ptr %pipe
  %end = load i32, ptr %end.ptr
  ; Read once: the pipe's core can set another range during this store.
  %next = load i32, ptr %next.ptr
  %memory = load ptr, ptr %memory.ptr
  %enabled = load i8, ptr %enabled.ptr
  %open = icmp ne i8 %enabled, 0
  %low = icmp uge i32 %next, %base
  %high = icmp ule i32 %next, %end
  %room = sub i32 %end, %next
  %fits = icmp ule i32 %size, %room
  %mapped = icmp ne ptr %memory, null
  %a = and i1 %open, %low
  %b = and i1 %high, %fits
  %c = and i1 %a, %b
  %ok = and i1 %c, %mapped
  br i1 %ok, label %append, label %slow, !prof !3
append:
  %at = zext i32 %next to i64
  %p = getelementptr i8, ptr %memory, i64 %at
  call void @store_be(ptr %p, i64 %v, i32 %size)
  %after = add i32 %next, %size
  store i32 %after, ptr %next.ptr
  ret void
slow:
  call preserve_allcc void @gather_slow(i32 %ea, i64 %v, i32 %size)
  ret void
}
define internal preserve_allcc void @gather_slow(i32 %ea, i64 %v, i32 %size) cold noinline "target-features"="-vzeroupper" {
  call void @ppc_gather_store(i32 %ea, i64 %v, i32 %size)
  ret void
}
define internal i32 @gather_status(ptr %c) alwaysinline {
  %p = getelementptr i8, ptr %c, i64 688
  %core = load i32, ptr %p
  %invalid = icmp ugt i32 %core, 2
  br i1 %invalid, label %fatal, label %read, !prof !0
fatal:
  %none = call i32 @ppc_read_pipe_status(i32 %core)
  ret i32 %none
read:
  %pipes = load ptr, ptr @ppc_gather_pipes
  %overflow.ptr = getelementptr %GatherPipe, ptr %pipes, i32 %core, i32 5
  %overflow = load atomic i8, ptr %overflow.ptr monotonic, align 1
  %set = zext i8 %overflow to i32
  %status = shl i32 %set, 1
  ret i32 %status
}
!3 = !{!"branch_weights", i32 2000, i32 1}
