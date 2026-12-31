; RUN: opt -mtriple=x86_64-unknown-linux-gnu -passes=objc-arc-contract -S < %s | FileCheck %s --check-prefixes=CHECK,RETAIN,UNDO
; RUN: opt -mtriple=aarch64-unknown-linux-gnu -passes=objc-arc-contract -S < %s | FileCheck %s --check-prefixes=CHECK,RETAIN,UNDO
; RUN: opt -mtriple=x86_64-pc-windows-msvc -passes=objc-arc-contract -S < %s | FileCheck %s --check-prefixes=CHECK,RETAIN,UNDO
; RUN: opt -mtriple=x86_64-w64-windows-gnu -passes=objc-arc-contract -S < %s | FileCheck %s --check-prefixes=CHECK,RETAIN,UNDO
; RUN: opt -mtriple=i686-pc-windows-msvc -passes=objc-arc-contract -S < %s | FileCheck %s --check-prefixes=CHECK,RETAIN,KEEP
; RUN: opt -mtriple=x86_64-apple-macosx10.9.0 -passes=objc-arc-contract -S < %s | FileCheck %s --check-prefixes=CHECK,RETAINRV,KEEP
; RUN: opt -mtriple=arm64-apple-ios9.0.0 -passes=objc-arc-contract -S < %s | FileCheck %s --check-prefixes=CHECK,RETAINRV,KEEP
; RUN: opt -mtriple=x86_64-unknown-unknown -passes=objc-arc-contract -S < %s | FileCheck %s --check-prefixes=CHECK,RETAINRV,KEEP
; RUN: opt -passes=objc-arc-contract -S < %s | FileCheck %s --check-prefixes=CHECK,RETAINRV,KEEP

; Only on Apple platforms, or if the module names no platform, does an
; objc_retain right after a call become objc_retainAutoreleasedReturnValue.
; After LTO, the call can be from a function without ARC that still relies on the
; reference in the autorelease pool, and the retain from an inlined function with
; ARC.

declare ptr @make()
declare void @use(ptr)
declare ptr @llvm.objc.retain(ptr)
declare ptr @llvm.objc.retainAutoreleasedReturnValue(ptr)
declare ptr @llvm.objc.unsafeClaimAutoreleasedReturnValue(ptr)
declare void @llvm.objc.release(ptr)

; CHECK-LABEL: define void @retain_after_call() {
; CHECK-NEXT:    %p = call ptr @make()
; RETAIN-NEXT:      [[R:%.*]] = call ptr @llvm.objc.retain(ptr %p)
; RETAINRV-NEXT:    [[R:%.*]] = call ptr @llvm.objc.retainAutoreleasedReturnValue(ptr %p)
; CHECK-NEXT:    call void @use(ptr [[R]])
; CHECK-NEXT:    call void @llvm.objc.release(ptr [[R]])
; CHECK-NEXT:    call void @use(ptr [[R]])
; CHECK-NEXT:    ret void
define void @retain_after_call() {
  %p = call ptr @make()
  call ptr @llvm.objc.retain(ptr %p) nounwind
  call void @use(ptr %p)
  call void @llvm.objc.release(ptr %p) nounwind
  call void @use(ptr %p)
  ret void
}

; What clang marks as taking a returned reference does so on every platform.

; CHECK-LABEL: define void @attached_retain() {
; CHECK-NEXT:    %p = notail call ptr @make() [ "clang.arc.attachedcall"(ptr @llvm.objc.retainAutoreleasedReturnValue) ]
; CHECK-NEXT:    call void @use(ptr %p)
define void @attached_retain() {
  %p = call ptr @make() [ "clang.arc.attachedcall"(ptr @llvm.objc.retainAutoreleasedReturnValue) ]
  call void @use(ptr %p)
  ret void
}

; CHECK-LABEL: define void @attached_claim() {
; CHECK-NEXT:    %p = notail call ptr @make() [ "clang.arc.attachedcall"(ptr @llvm.objc.unsafeClaimAutoreleasedReturnValue) ]
define void @attached_claim() {
  %p = call ptr @make() [ "clang.arc.attachedcall"(ptr @llvm.objc.unsafeClaimAutoreleasedReturnValue) ]
  ret void
}

; Code compiled at -O0 has calls to the runtime functions without the bundle. For
; the architectures where clang uses the bundle otherwise, don't let them take a
; reference, except on Apple platforms.

; CHECK-LABEL: define void @unattached_retain() {
; CHECK-NEXT:    %p = call ptr @make()
; UNDO-NEXT:     [[R:%.*]] = call ptr @llvm.objc.retain(ptr %p)
; KEEP-NEXT:     [[R:%.*]] = call ptr @llvm.objc.retainAutoreleasedReturnValue(ptr %p)
; CHECK-NEXT:    call void @use(ptr [[R]])
; CHECK-NEXT:    ret void
define void @unattached_retain() {
  %p = call ptr @make()
  %r = call ptr @llvm.objc.retainAutoreleasedReturnValue(ptr %p) nounwind
  call void @use(ptr %r)
  ret void
}

; CHECK-LABEL: define void @unattached_claim() {
; CHECK-NEXT:    %p = call ptr @make()
; KEEP-NEXT:     [[R:%.*]] = call ptr @llvm.objc.unsafeClaimAutoreleasedReturnValue(ptr %p)
; UNDO-NEXT:     call void @use(ptr %p)
; KEEP-NEXT:     call void @use(ptr [[R]])
; CHECK-NEXT:    ret void
define void @unattached_claim() {
  %p = call ptr @make()
  %r = call ptr @llvm.objc.unsafeClaimAutoreleasedReturnValue(ptr %p) nounwind
  call void @use(ptr %r)
  ret void
}
