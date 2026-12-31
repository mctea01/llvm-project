; RUN: opt -mtriple=x86_64-windows-msvc -passes=objc-arc -S < %s | FileCheck %s

; Calls that replace others in a funclet need its token too. Without it they
; are undefined behavior, and the code after them is deleted.

; CHECK-LABEL: define void @load_weak_after_init(
; CHECK:       catch:
; CHECK:         call ptr @llvm.objc.initWeak(
; CHECK-NEXT:    tail call ptr @llvm.objc.retain(ptr %init) {{.*}}[ "funclet"(token %pad) ]
; CHECK-NOT:     loadWeakRetained
define void @load_weak_after_init() personality ptr @__CxxFrameHandler3 {
entry:
  %exn.slot = alloca ptr
  %weak = alloca ptr
  invoke void @may_throw(ptr null) to label %cont unwind label %dispatch

dispatch:
  %switch = catchswitch within none [label %catch] unwind to caller

catch:
  %pad = catchpad within %switch [ptr null, i32 64, ptr %exn.slot]
  %obj = load ptr, ptr %exn.slot
  %init = call ptr @llvm.objc.initWeak(ptr %weak, ptr %obj) [ "funclet"(token %pad) ]
  %strong = call ptr @llvm.objc.loadWeakRetained(ptr %weak) [ "funclet"(token %pad) ]
  call void @may_throw(ptr %strong) [ "funclet"(token %pad) ]
  call void @llvm.objc.release(ptr %strong) [ "funclet"(token %pad) ]
  call void @may_throw(ptr %weak) [ "funclet"(token %pad) ]
  catchret from %pad to label %cont

cont:
  ret void
}

; CHECK-LABEL: define void @load_weak_twice(
; CHECK:       catch:
; CHECK:         %first = call ptr @llvm.objc.loadWeakRetained(
; CHECK-NEXT:    tail call ptr @llvm.objc.retain(ptr %first) {{.*}}[ "funclet"(token %pad) ]
define void @load_weak_twice(ptr %weak) personality ptr @__CxxFrameHandler3 {
entry:
  invoke void @may_throw(ptr null) to label %cont unwind label %dispatch

dispatch:
  %switch = catchswitch within none [label %catch] unwind to caller

catch:
  %pad = catchpad within %switch [ptr null, i32 64, ptr null]
  %first = call ptr @llvm.objc.loadWeakRetained(ptr %weak) [ "funclet"(token %pad) ]
  %second = call ptr @llvm.objc.loadWeakRetained(ptr %weak) [ "funclet"(token %pad) ]
  call void @may_throw(ptr %second) [ "funclet"(token %pad) ]
  call void @llvm.objc.release(ptr %second) [ "funclet"(token %pad) ]
  call void @llvm.objc.release(ptr %first) [ "funclet"(token %pad) ]
  catchret from %pad to label %cont

cont:
  ret void
}

; CHECK-LABEL: define void @unused_autorelease(
; CHECK:       catch:
; CHECK:         call void @llvm.objc.release(ptr %obj) {{.*}}[ "funclet"(token %pad) ]
; CHECK-NOT:     autorelease
define void @unused_autorelease() personality ptr @__CxxFrameHandler3 {
entry:
  invoke void @may_throw(ptr null) to label %cont unwind label %dispatch

dispatch:
  %switch = catchswitch within none [label %catch] unwind to caller

catch:
  %pad = catchpad within %switch [ptr null, i32 64, ptr null]
  %obj = call ptr @create() [ "funclet"(token %pad) ]
  %unused = call ptr @llvm.objc.autorelease(ptr %obj) [ "funclet"(token %pad) ]
  catchret from %pad to label %cont

cont:
  ret void
}

; CHECK-LABEL: define void @claim_after_return(
; CHECK:       catch:
; CHECK:         tail call void @llvm.objc.release(ptr %obj) {{.*}}[ "funclet"(token %pad) ]
; CHECK-NOT:     ReturnValue
; CHECK:       ret void
define void @claim_after_return() personality ptr @__CxxFrameHandler3 {
entry:
  invoke void @may_throw(ptr null) to label %cont unwind label %dispatch

dispatch:
  %switch = catchswitch within none [label %catch] unwind to caller

catch:
  %pad = catchpad within %switch [ptr null, i32 64, ptr null]
  %obj = call ptr @create() [ "funclet"(token %pad) ]
  %returned = call ptr @llvm.objc.autoreleaseReturnValue(ptr %obj) [ "funclet"(token %pad) ]
  %claimed = call ptr @llvm.objc.unsafeClaimAutoreleasedReturnValue(ptr %returned) [ "funclet"(token %pad) ]
  catchret from %pad to label %cont

cont:
  ret void
}

declare void @may_throw(ptr)
declare noalias ptr @create()
declare i32 @__CxxFrameHandler3(...)
