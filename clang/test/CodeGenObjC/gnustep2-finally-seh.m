// RUN: %clang_cc1 -triple x86_64-pc-windows-msvc -emit-llvm -fblocks -fexceptions -fobjc-exceptions -fobjc-runtime=gnustep-2.2 -o - %s | FileCheck %s

// The @finally block is a function. It runs where the @try statement ends, not
// at the end of the enclosing scope, and only once on each path. An exception
// is caught for it and rethrown, so that the block may throw another one.

void try_body(void);
void finally_body(void);
void after(void);
int cond(void);

// CHECK-LABEL: define dso_local void @finally_only()
// CHECK: invoke void @try_body()
// CHECK-NEXT: to label %[[CONT:.*]] unwind label %[[EH:.*]]
// CHECK: [[EH]]:
// CHECK-NEXT: %[[CS:.*]] = catchswitch within none [label %finally.catchall] unwind to caller
// CHECK: [[CONT]]:
// CHECK-NEXT: call void @[[FIN:__objc_finally[0-9.]*]](ptr %agg.captured)
// CHECK-NEXT: call void @after()
// CHECK-NEXT: ret void
// CHECK: finally.catchall:
// CHECK-NEXT: %[[CP:.*]] = catchpad within %[[CS]] [ptr null, i32 64, ptr null]
// CHECK-NEXT: call void @[[FIN]](ptr %agg.captured) [ "funclet"(token %[[CP]]) ]
// CHECK-NEXT: call void @objc_exception_rethrow() {{.*}}[ "funclet"(token %[[CP]]) ]
// CHECK-NEXT: unreachable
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
// CHECK: call void @__objc_finally{{.*}}(ptr %agg.captured)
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

// It also runs when a handler throws.
// CHECK-LABEL: define dso_local void @catch_finally()
// CHECK: catchswitch within none [label %[[CATCH:.*]]] unwind label %[[EH2:.*]]
// CHECK: [[CATCH]]:
// CHECK: %[[CP2:.*]] = catchpad within
// CHECK: invoke void @after() [ "funclet"(token %[[CP2]]) ]
// CHECK-NEXT: to label %{{.*}} unwind label %[[EH2]]
// CHECK: [[EH2]]:
// CHECK-NEXT: catchswitch within none [label %finally.catchall] unwind to caller
void catch_finally(void) {
  @try {
    try_body();
  } @catch (id e) {
    after();
  } @finally {
    finally_body();
  }
}

// Variables, self and blocks, also in nested @finally blocks.
__attribute__((objc_root_class)) @interface A {
  int n;
}
@end
@implementation A
// CHECK-LABEL: define internal void @_i_A__m(
// CHECK: %[[SELF:.*]] = getelementptr inbounds nuw %struct.anon{{.*}}, ptr %agg.captured, i32 0, i32 1
// CHECK-NEXT: store ptr %self.addr, ptr %[[SELF]]
// CHECK: call void @__objc_finally{{.*}}(ptr %agg.captured)
// CHECK: define internal void @_block_invoke(
// CHECK: call void @__objc_finally{{.*}}(ptr %agg.captured)
- (void)m {
  int x = 0;
  @try {
    try_body();
  } @finally {
    x++;
    @try {
      try_body();
    } @finally {
      x++;
      n = x;
    }
    void (^b)(void) = ^{
      @try {
        try_body();
      } @finally {
        n++;
      }
    };
    b();
  }
}
@end

// '@throw;' in the @finally block of a @catch.
// CHECK-LABEL: define dso_local void @rethrow_in_finally()
// CHECK: define internal void @__objc_finally{{.*}}(
// CHECK: call void @objc_exception_rethrow()
// CHECK-NEXT: unreachable
void rethrow_in_finally(void) {
  @try {
    try_body();
  } @catch (id e) {
    @try {
      try_body();
    } @finally {
      @throw;
    }
  }
}
