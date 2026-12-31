; RUN: opt -passes=verify -disable-output < %s

; An unreachable block belongs to no funclet, so an intrinsic call in it needs no
; funclet token.

define void @unreachable_block() personality ptr @__CxxFrameHandler3 {
entry:
  ret void

dead:
  %0 = call ptr @llvm.objc.retain(ptr null)
  ret void
}

declare i32 @__CxxFrameHandler3(...)
declare ptr @llvm.objc.retain(ptr)
