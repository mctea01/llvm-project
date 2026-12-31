; RUN: opt -mtriple=x86_64-windows-msvc -passes=objc-arc -S < %s | FileCheck %s --check-prefix=OPT
; RUN: opt -mtriple=x86_64-windows-msvc -passes=objc-arc-contract -S < %s | FileCheck %s --check-prefix=CONTRACT

; An unreachable block belongs to no funclet, so the calls that the passes insert
; into it get no funclet token.

; OPT-LABEL: define void @phi(
; OPT:       dead.then:
; OPT-NEXT:    call void @llvm.objc.release(ptr %x){{( #[0-9]+)?$}}
; OPT-NEXT:    br label %dead.join
define void @phi(ptr %x, i1 %c) personality ptr @__CxxFrameHandler3 {
entry:
  ret void

dead:
  br i1 %c, label %dead.then, label %dead.else

dead.then:
  br label %dead.join

dead.else:
  br label %dead.join

dead.join:
  %p = phi ptr [ %x, %dead.then ], [ null, %dead.else ]
  call void @llvm.objc.release(ptr %p), !clang.imprecise_release !0
  ret void
}

; CONTRACT-LABEL: define void @store_strong(
; CONTRACT:       dead:
; CONTRACT-NEXT:    call void @llvm.objc.storeStrong(ptr %p, ptr %x){{( #[0-9]+)?$}}
; CONTRACT-NEXT:    ret void
define void @store_strong(ptr %p, ptr %x) personality ptr @__CxxFrameHandler3 {
entry:
  ret void

dead:
  %new = call ptr @llvm.objc.retain(ptr %x)
  %old = load ptr, ptr %p
  store ptr %new, ptr %p
  call void @llvm.objc.release(ptr %old)
  ret void
}

; CONTRACT-LABEL: define void @attached_call(
; CONTRACT:       dead:
; CONTRACT-NEXT:    %x = notail call ptr @make() [ "clang.arc.attachedcall"(ptr @llvm.objc.retainAutoreleasedReturnValue) ]
; CONTRACT-NEXT:    call void @llvm.objc.release(ptr %x)
; CONTRACT-NEXT:    ret void
define void @attached_call() personality ptr @__CxxFrameHandler3 {
entry:
  ret void

dead:
  %x = call ptr @make() [ "clang.arc.attachedcall"(ptr @llvm.objc.retainAutoreleasedReturnValue) ]
  call void @llvm.objc.release(ptr %x)
  ret void
}

declare ptr @make()
declare i32 @__CxxFrameHandler3(...)
declare ptr @llvm.objc.retain(ptr)
declare ptr @llvm.objc.retainAutoreleasedReturnValue(ptr)
declare void @llvm.objc.release(ptr)

!0 = !{}
