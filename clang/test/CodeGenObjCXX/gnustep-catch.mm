// RUN: %clang_cc1 -triple x86_64-pc-windows-msvc -emit-llvm -fblocks -fobjc-arc -fobjc-runtime-has-weak -fexceptions -fcxx-exceptions -fobjc-exceptions -fobjc-runtime=gnustep-2.2 -o - %s | FileCheck %s --check-prefix=MSVC
// RUN: %clang_cc1 -triple x86_64-unknown-linux-gnu -emit-llvm -fblocks -fobjc-arc -fobjc-runtime-has-weak -fexceptions -fcxx-exceptions -fobjc-exceptions -fobjc-runtime=gnustep-2.2 -o - %s | FileCheck %s --check-prefix=ITANIUM
// RUN: %clang_cc1 -triple x86_64-w64-windows-gnu -emit-llvm -fblocks -fobjc-arc -fobjc-runtime-has-weak -fexceptions -fcxx-exceptions -fobjc-exceptions -fobjc-runtime=gnustep-2.2 -o - %s | FileCheck %s --check-prefix=ITANIUM

// C++ handlers for Objective-C objects.

__attribute__((objc_root_class)) @interface E
@end
void body();
void use(id);

// The handler owns the object.
// MSVC-LABEL: define dso_local void @"?strong@@YAXXZ"()
// MSVC: %[[CP:.*]] = catchpad within %{{.*}} [ptr @"??_R0PEAUE@@@8", i32 0, ptr %e]
// MSVC-NEXT: %[[RAW:.*]] = load ptr, ptr %e
// MSVC-NEXT: %[[OBJ:.*]] = call ptr @llvm.objc.retain(ptr %[[RAW]]) {{.*}}[ "funclet"(token %[[CP]]) ]
// MSVC-NEXT: store ptr %[[OBJ]], ptr %e
// MSVC: call void @llvm.objc.storeStrong(ptr %e, ptr null)
// ITANIUM-LABEL: define {{.*}} @_Z6strongv()
// ITANIUM: %[[EXN:.*]] = call ptr @__cxa_begin_catch(
// ITANIUM: call ptr @llvm.objc.retain(ptr %[[EXN]])
void strong() {
  try {
    body();
  } catch (E *e) {
    use(e);
  }
}

// MSVC-LABEL: define dso_local void @"?any@@YAXXZ"()
// MSVC: catchpad within %{{.*}} [ptr @"??_R0PEAUobjc_object@@@8", i32 0, ptr %e]
// MSVC: call ptr @llvm.objc.retain(
void any() {
  try {
    body();
  } catch (id e) {
    use(e);
  }
}

// MSVC-LABEL: define dso_local void @"?weak@@YAXXZ"()
// MSVC: catchpad within %{{.*}} [ptr @"??_R0PEAUE@@@8", i32 0, ptr %exn.object]
// MSVC: %[[RAW2:.*]] = load ptr, ptr %exn.object
// MSVC-NEXT: call ptr @llvm.objc.initWeak(ptr %e, ptr %[[RAW2]])
void weak() {
  try {
    body();
  } catch (__weak E *e) {
    use(e);
  }
}

// MSVC-LABEL: define dso_local void @"?unretained@@YAXXZ"()
// MSVC-NOT: @llvm.objc.retain(
// MSVC: call void @"?use@@
void unretained() {
  try {
    body();
  } catch (__unsafe_unretained E *e) {
    use(e);
  }
}

// A reference refers to a pointer to the object, not to the object.
// MSVC-LABEL: define dso_local void @"?reference@@YAXXZ"()
// MSVC: catchpad within %{{.*}} [ptr @"??_R0PEAUE@@@8", i32 8, ptr %e]
// ITANIUM-LABEL: define {{.*}} @_Z9referencev()
// ITANIUM: %[[EXN2:.*]] = call ptr @__cxa_begin_catch(
// ITANIUM-NEXT: store ptr %[[EXN2]], ptr %exn.byref.tmp
// ITANIUM-NEXT: store ptr %exn.byref.tmp, ptr %e
void reference() {
  try {
    body();
  } catch (E *const &e) {
    use(e);
  }
}

// The C++ runtime of Itanium targets takes a block for a fundamental type, and
// gives the address of the pointer.
// MSVC-LABEL: define dso_local void @"?block@@YAXXZ"()
// MSVC: call ptr @llvm.objc.retain(
// ITANIUM-LABEL: define {{.*}} @_Z5blockv()
// ITANIUM: %[[EXN3:.*]] = call ptr @__cxa_begin_catch(
// ITANIUM-NEXT: %[[BLOCK:.*]] = load ptr, ptr %[[EXN3]]
// ITANIUM-NEXT: call ptr @llvm.objc.retain(ptr %[[BLOCK]])
void block() {
  try {
    body();
  } catch (void (^b)()) {
    b();
  }
}

// ITANIUM-LABEL: define {{.*}} @_Z15block_referencev()
// ITANIUM: %[[EXN4:.*]] = call ptr @__cxa_begin_catch(
// ITANIUM-NEXT: store ptr %[[EXN4]], ptr %b
void block_reference() {
  try {
    body();
  } catch (void (^const &b)()) {
    b();
  }
}
