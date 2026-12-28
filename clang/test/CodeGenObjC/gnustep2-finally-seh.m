// RUN: %clang_cc1 -triple x86_64-pc-windows-msvc -emit-llvm -fexceptions -fobjc-exceptions -fobjc-runtime=gnustep-2.2 -o - %s | FileCheck %s

// The outlined @finally block runs where the @try statement ends, not at the
// end of the enclosing scope, and only once on each path.

void try_body(void);
void finally_body(void);
void after(void);
int cond(void);

// CHECK-LABEL: define dso_local void @finally_only()
// CHECK: invoke void @try_body()
// CHECK-NEXT: to label %[[CONT:.*]] unwind label %[[EH:.*]]
// CHECK: [[CONT]]:
// CHECK: call void @"?fin$0@0@finally_only@@"(i8 noundef 0,
// CHECK-NEXT: call void @after()
// CHECK-NEXT: ret void
// CHECK: [[EH]]:
// CHECK-NEXT: cleanuppad within none []
// CHECK: call void @"?fin$0@0@finally_only@@"(i8 noundef 1,
// CHECK-NOT: @"?fin$0@0@finally_only@@"(i8
// CHECK: }
void finally_only(void) {
  @try {
    try_body();
  } @finally {
    finally_body();
  }
  after();
}

// break leaves through the @finally block, inside the loop.
// CHECK-LABEL: define dso_local void @in_loop()
// CHECK: for.cond:
// CHECK: invoke i32 @cond()
// CHECK: call void @"?fin$0@0@in_loop@@"(i8 noundef %{{.*}},
// CHECK: switch i32 %{{.*}}, label
// CHECK: cleanup.cont:
// CHECK-NEXT: call void @after()
// CHECK-NEXT: br label %for.cond
void in_loop(void) {
  for (;;) {
    @try {
      if (cond())
        break;
    } @finally {
      finally_body();
    }
    after();
  }
}

// The cleanup covers the handlers.
// CHECK-LABEL: define dso_local void @catch_finally()
// CHECK: %[[CS:.*]] = catchswitch within none [label %[[CATCH:.*]]] unwind label %[[EH2:.*]]
// CHECK: [[CLEANUP:cleanup.*]]:
// CHECK: call void @"?fin$0@0@catch_finally@@"(i8 noundef %
// CHECK: [[CATCH]]:
// CHECK: %[[CP:.*]] = catchpad within %[[CS]]
// CHECK: invoke void @after() [ "funclet"(token %[[CP]]) ]
// CHECK-NEXT: to label %{{.*}} unwind label %[[EH2]]
// CHECK: br label %[[CLEANUP]]
// CHECK: [[EH2]]:
// CHECK-NEXT: cleanuppad within none []
// CHECK: call void @"?fin$0@0@catch_finally@@"(i8 noundef 1,
void catch_finally(void) {
  @try {
    try_body();
  } @catch (id e) {
    after();
  } @finally {
    finally_body();
  }
}

// CHECK-LABEL: define internal void @"?fin$0@0@catch_finally@@"
// CHECK: call void @finally_body()
