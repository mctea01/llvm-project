; RUN: opt < %s -passes=deadargelim -S | FileCheck %s
; RUN: opt < %s -passes='deadargelim,cgscc(inline)' -S | FileCheck %s --check-prefix=INLINE

; The operand bundle "clang.arc.attachedcall" uses the return value of the call,
; also when nothing else does. After instcombine has replaced a call that returns
; its argument, llvm.objc.clang.arc.noop.use no longer uses the call.

declare ptr @llvm.objc.retainAutoreleasedReturnValue(ptr)
declare ptr @llvm.objc.unsafeClaimAutoreleasedReturnValue(ptr)
declare void @llvm.objc.clang.arc.noop.use(...)
declare void @llvm.objc.release(ptr)
declare void @g()
declare i32 @__gxx_personality_v0(...)

; CHECK-LABEL: define internal ptr @retain(ptr returned %x) {
; CHECK-NEXT:    call void @g()
; CHECK-NEXT:    ret ptr %x
define internal ptr @retain(ptr returned %x) {
  call void @g()
  ret ptr %x
}

; CHECK-LABEL: define void @test_retain(ptr %x) {
; CHECK-NEXT:    %r = call ptr @retain(ptr %x) [ "clang.arc.attachedcall"(ptr @llvm.objc.retainAutoreleasedReturnValue) ]
; INLINE-LABEL: define void @test_retain(ptr %x) {
; INLINE-NEXT:    call void @g()
; INLINE-NEXT:    {{%.*}} = call ptr @llvm.objc.retain(ptr %x)
; INLINE-NEXT:    call void (...) @llvm.objc.clang.arc.noop.use(ptr %x)
; INLINE-NEXT:    call void @llvm.objc.release(ptr %x)
; INLINE-NEXT:    ret void
define void @test_retain(ptr %x) {
  %r = call ptr @retain(ptr %x) [ "clang.arc.attachedcall"(ptr @llvm.objc.retainAutoreleasedReturnValue) ]
  call void (...) @llvm.objc.clang.arc.noop.use(ptr %x)
  call void @llvm.objc.release(ptr %x)
  ret void
}

; CHECK-LABEL: define internal ptr @claim(ptr returned %x) {
define internal ptr @claim(ptr returned %x) {
  call void @g()
  ret ptr %x
}

; CHECK-LABEL: define void @test_claim(ptr %x)
; CHECK:         invoke ptr @claim(ptr %x) [ "clang.arc.attachedcall"(ptr @llvm.objc.unsafeClaimAutoreleasedReturnValue) ]
define void @test_claim(ptr %x) personality ptr @__gxx_personality_v0 {
  %r = invoke ptr @claim(ptr %x) [ "clang.arc.attachedcall"(ptr @llvm.objc.unsafeClaimAutoreleasedReturnValue) ]
          to label %cont unwind label %lpad

cont:
  ret void

lpad:
  %lp = landingpad { ptr, i32 }
          cleanup
  resume { ptr, i32 } %lp
}

; One call with the bundle is enough, whatever the order of the calls.

; CHECK-LABEL: define internal ptr @mixed(ptr %x) {
; CHECK-NEXT:    call void @g()
; CHECK-NEXT:    ret ptr %x
define internal ptr @mixed(ptr %x) {
  call void @g()
  ret ptr %x
}

; CHECK-LABEL: define void @test_mixed(ptr %x) {
; CHECK-NEXT:    %r0 = call ptr @mixed(ptr %x)
; CHECK-NEXT:    %r1 = call ptr @mixed(ptr %x) [ "clang.arc.attachedcall"(ptr @llvm.objc.retainAutoreleasedReturnValue) ]
; CHECK-NEXT:    %r2 = call ptr @mixed(ptr %x)
define void @test_mixed(ptr %x) {
  %r0 = call ptr @mixed(ptr %x)
  %r1 = call ptr @mixed(ptr %x) [ "clang.arc.attachedcall"(ptr @llvm.objc.retainAutoreleasedReturnValue) ]
  %r2 = call ptr @mixed(ptr %x)
  ret void
}

; An argument that has no use is still removed.

; CHECK-LABEL: define internal ptr @dead_arg(ptr %x) {
define internal ptr @dead_arg(ptr %x, i32 %DEAD) {
  call void @g()
  ret ptr %x
}

; CHECK-LABEL: define void @test_dead_arg(ptr %x) {
; CHECK-NEXT:    {{%.*}} = call ptr @dead_arg(ptr %x) [ "clang.arc.attachedcall"(ptr @llvm.objc.retainAutoreleasedReturnValue) ]
define void @test_dead_arg(ptr %x) {
  %r = call ptr @dead_arg(ptr %x, i32 1) [ "clang.arc.attachedcall"(ptr @llvm.objc.retainAutoreleasedReturnValue) ]
  ret void
}

; Without the bundle, the return value and then the argument are removed.

; CHECK-LABEL: define internal void @no_bundle() {
; CHECK-NEXT:    call void @g()
; CHECK-NEXT:    ret void
define internal ptr @no_bundle(ptr returned %x) {
  call void @g()
  ret ptr %x
}

; CHECK-LABEL: define void @test_no_bundle(ptr %x) {
; CHECK-NEXT:    call void @no_bundle()
define void @test_no_bundle(ptr %x) {
  %r = call ptr @no_bundle(ptr %x)
  ret void
}
