; RUN: opt -mtriple=x86_64-windows-msvc -passes=objc-arc -S < %s | FileCheck %s

; The pass splits the critical edge from the invoke to %join and then puts a
; call into the new block, which belongs to the same funclet as the invoke.

; CHECK-LABEL: define void @split_in_funclet(
; CHECK:       catch:
; CHECK:         %obj = invoke ptr @make()
; CHECK-NEXT:            to label %[[SPLIT:.*]] unwind label %cleanup
; CHECK:       [[SPLIT]]:
; CHECK-NEXT:    call void @llvm.objc.release(ptr %obj) {{.*}}[ "funclet"(token %pad) ]
; CHECK-NEXT:    br label %join
define void @split_in_funclet(i1 %c) personality ptr @__CxxFrameHandler3 {
entry:
  invoke void @may_throw() to label %exit unwind label %dispatch

dispatch:
  %switch = catchswitch within none [label %catch.start] unwind to caller

catch.start:
  %pad = catchpad within %switch [ptr null, i32 64, ptr null]
  br i1 %c, label %catch, label %join

catch:
  %obj = invoke ptr @make() [ "funclet"(token %pad), "clang.arc.attachedcall"(ptr @llvm.objc.retainAutoreleasedReturnValue) ]
          to label %join unwind label %cleanup

join:
  %phi = phi ptr [ null, %catch.start ], [ %obj, %catch ]
  call void @llvm.objc.release(ptr %phi) [ "funclet"(token %pad) ], !clang.imprecise_release !0
  catchret from %pad to label %exit

cleanup:
  %inner = cleanuppad within %pad []
  cleanupret from %inner unwind to caller

exit:
  ret void
}

declare void @may_throw()
declare ptr @make()
declare i32 @__CxxFrameHandler3(...)
declare ptr @llvm.objc.retainAutoreleasedReturnValue(ptr)
declare void @llvm.objc.release(ptr)

!0 = !{}
