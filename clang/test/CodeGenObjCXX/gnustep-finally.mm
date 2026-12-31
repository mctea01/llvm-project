// RUN: %clang_cc1 -triple x86_64-unknown-linux-gnu -emit-llvm -fexceptions -fcxx-exceptions -fobjc-exceptions -fobjc-runtime=gnustep-2.2 -o - %s | FileCheck %s
// RUN: %clang_cc1 -triple x86_64-unknown-linux-gnu -emit-llvm -fexceptions -fcxx-exceptions -fobjc-exceptions -fobjc-runtime=gnustep-1.9 -o - %s | FileCheck %s
// RUN: %clang_cc1 -triple x86_64-w64-windows-gnu -emit-llvm -fexceptions -fcxx-exceptions -fobjc-exceptions -fobjc-runtime=gnustep-2.2 -o - %s | FileCheck %s
// RUN: %clang_cc1 -triple x86_64-apple-macosx10.15 -emit-llvm -fexceptions -fcxx-exceptions -fobjc-exceptions -o - %s | FileCheck %s --check-prefix=APPLE

// Handlers in Objective-C++ use the C++ runtime. What they rethrow has to be
// marked with __cxa_rethrow, or __cxa_end_catch destroys it on its way out.

void body();
void finally_body();

// CHECK-LABEL: define {{.*}}finally_onlyv(
// CHECK-NOT: _Unwind_Resume_or_Rethrow
// CHECK: finally.rethrow:
// CHECK-NEXT: invoke {{void|ptr}} @__cxa_rethrow()
// CHECK: call ptr @__cxa_begin_catch(
// CHECK: invoke void @__cxa_end_catch()
// CHECK-NOT: _Unwind_Resume_or_Rethrow
// CHECK: }
// APPLE-LABEL: define {{.*}}finally_onlyv(
// APPLE: finally.rethrow:
// APPLE-NEXT: invoke void @objc_exception_rethrow()
// APPLE: }
void finally_only() {
  @try {
    body();
  } @finally {
    finally_body();
  }
}

// The caught exception need not be an Objective-C object.
// CHECK-LABEL: define {{.*}}rethrow_allv(
// CHECK: call ptr @__cxa_begin_catch(
// CHECK: invoke {{void|ptr}} @__cxa_rethrow()
// CHECK-NOT: @objc_exception_throw
// CHECK: }
void rethrow_all() {
  @try {
    body();
  } @catch (...) {
    @throw;
  }
}

// A new throw of the same object is a new exception.
// CHECK-LABEL: define {{.*}}throw_againv(
// CHECK: invoke void @objc_exception_throw(
// CHECK: }
void throw_again() {
  @try {
    body();
  } @catch (id e) {
    @throw e;
  }
}

// '@throw;' in an '@finally' that an exception runs passes on that one, like
// 'throw;' would, and not the one that the '@catch' around it handles. In
// Objective-C it is the latter.
// CHECK-LABEL: define {{.*}}rethrow_in_finallyv(
// CHECK-NOT: @objc_exception_throw
// CHECK: cleanup:
// CHECK: invoke {{void|ptr}} @__cxa_rethrow()
// CHECK: finally.catchall:
// CHECK: call ptr @__cxa_begin_catch(
// CHECK: br label %cleanup
// CHECK: }
void rethrow_in_finally() {
  @try {
    body();
  } @catch (id e) {
    @try {
      body();
    } @finally {
      @throw;
    }
  }
}
