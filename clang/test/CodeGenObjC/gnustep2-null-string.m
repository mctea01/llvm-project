// RUN: %clang_cc1 -triple x86_64-unknown-linux-gnu -emit-llvm -fobjc-runtime=gnustep-2.2 -fconstant-string-class NSConstantString -o - %s | FileCheck %s
// RUN: %clang_cc1 -triple x86_64-unknown-linux-gnu -emit-llvm -O2 -fobjc-runtime=gnustep-2.2 -fconstant-string-class NSConstantString -o - %s | FileCheck --check-prefixes=CHECK,OPT %s

// The placeholder of __objc_constant_string is there although the file has a
// constant string: the optimizers delete the string, and __start_/__stop_
// need the section.
@interface NSConstantString
@end

static void ignore(id s) {}
void f(void) { ignore(@"a string that is too long to be a tagged pointer"); }

// CHECK: @.objc_null_constant_string = linkonce_odr hidden global {{.*}} section "__objc_constant_string", comdat
// CHECK: @llvm.used = {{.*}}@.objc_null_constant_string
// OPT-NOT: NSConstantString
