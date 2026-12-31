; RUN: opt -aa-pipeline=basic-aa -passes=attributor -S < %s | FileCheck %s
; RUN: opt -aa-pipeline=basic-aa -passes=attributor-cgscc -S < %s | FileCheck %s

; The operand bundle "clang.arc.attachedcall" uses the return value of the call,
; also when nothing else does: the call can't be removed and the callee has to
; return the object.

@g0 = global i8 0

declare ptr @llvm.objc.retainAutoreleasedReturnValue(ptr)
declare void @llvm.objc.release(ptr)
declare void @g()

; CHECK-LABEL: define internal {{.*}}ptr @argument(
; CHECK-NEXT:    call void @g()
; CHECK-NEXT:    ret ptr %x
define internal ptr @argument(ptr %x) noinline {
  call void @g()
  ret ptr %x
}

; CHECK-LABEL: define internal {{.*}}ptr @constant(
; CHECK-NEXT:    ret ptr @g0
define internal ptr @constant() noinline {
  ret ptr @g0
}

; CHECK-LABEL: define internal {{.*}}ptr @no_bundle(
; CHECK-NEXT:    call void @g()
; CHECK-NEXT:    ret ptr undef
define internal ptr @no_bundle(ptr %x) noinline {
  call void @g()
  ret ptr %x
}

; CHECK-LABEL: define void @caller(
; CHECK-NEXT:    {{%.*}} = call {{.*}}ptr @argument(ptr {{.*}}%x) {{.*}}[ "clang.arc.attachedcall"(ptr @llvm.objc.retainAutoreleasedReturnValue) ]
; CHECK-NEXT:    call void @llvm.objc.release(ptr %x)
; CHECK-NEXT:    {{%.*}} = call {{.*}}ptr @constant() {{.*}}[ "clang.arc.attachedcall"(ptr @llvm.objc.retainAutoreleasedReturnValue) ]
; CHECK-NEXT:    call void @llvm.objc.release(ptr {{.*}}@g0)
; CHECK-NEXT:    {{%.*}} = call {{.*}}ptr @no_bundle()
; CHECK-NEXT:    ret void
define void @caller(ptr %x) {
  %r0 = call ptr @argument(ptr %x) [ "clang.arc.attachedcall"(ptr @llvm.objc.retainAutoreleasedReturnValue) ]
  call void @llvm.objc.release(ptr %x)
  %r1 = call ptr @constant() [ "clang.arc.attachedcall"(ptr @llvm.objc.retainAutoreleasedReturnValue) ]
  call void @llvm.objc.release(ptr @g0)
  %r2 = call ptr @no_bundle(ptr %x)
  ret void
}
