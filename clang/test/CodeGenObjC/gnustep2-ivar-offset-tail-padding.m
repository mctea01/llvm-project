// RUN: %clang_cc1 -triple x86_64-unknown-freebsd -emit-llvm -fobjc-runtime=gnustep-2.0 -o - %s | FileCheck %s
// RUN: %clang_cc1 -triple x86_64-pc-windows-msvc -emit-llvm -fobjc-runtime=gnustep-2.2 -o - %s | FileCheck %s
// RUN: %clang_cc1 -triple x86_64-unknown-linux-gnu -emit-llvm -fobjc-runtime=gnustep-1.9 -o - %s | FileCheck --check-prefix=CHECK1 %s

// An ivar placed in the superclass's tail padding gets a negative offset
// relative to the superclass's instance size (A is 16 bytes, B.d is at 9). This
// holds for both the 2.x and the non-fragile 1.x ABI.

@interface Root { id isa; } @end
@interface A : Root { char c; } @end
@interface B : A { char d; } @end
@implementation Root @end
@implementation A @end
@implementation B @end

// CHECK: @__objc_ivar_offset_B.d.c = {{.*}}global i32 -7
// CHECK1: @__objc_ivar_offset_value_B.d = {{.*}}global i32 -7
