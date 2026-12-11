// RUN: %clang_cc1 -Werror -ffreestanding -fms-extensions -fms-compatibility \
// RUN:   -fms-compatibility-version=19.40 -triple i686-pc-windows-msvc -O1 \
// RUN:   -emit-llvm %s -o - | FileCheck %s --check-prefixes=CHECK
// RUN: %clang_cc1 -Werror -ffreestanding -fms-extensions -fms-compatibility \
// RUN:   -fms-compatibility-version=19.40 -triple x86_64-pc-windows-msvc -O1 \
// RUN:   -emit-llvm %s -o - | FileCheck %s --check-prefixes=CHECK,CHECK-X64

#include <intrin.h>

unsigned int test_udiv64(unsigned __int64 a, unsigned int b, unsigned int *r) {
  return _udiv64(a, b, r);
}
// CHECK-LABEL: @test_udiv64
// CHECK: asm "div$(l$) $4"

int test_div64(__int64 a, int b, int *r) { return _div64(a, b, r); }
// CHECK-LABEL: @test_div64
// CHECK: asm "idiv$(l$) $4"

unsigned char test_addcarry_u8(unsigned char c, unsigned char a,
                               unsigned char b, unsigned char *o) {
  return _addcarry_u8(c, a, b, o);
}
// CHECK-LABEL: @test_addcarry_u8
// CHECK: lshr i32 %{{.*}}, 8

unsigned char test_subborrow_u16(unsigned char c, unsigned short a,
                                 unsigned short b, unsigned short *o) {
  return _subborrow_u16(c, a, b, o);
}
// CHECK-LABEL: @test_subborrow_u16
// CHECK: lshr i32 %{{.*}}, 31

unsigned int test_load_be_u32(const void *p) { return _load_be_u32(p); }
// CHECK-LABEL: @test_load_be_u32
// CHECK: call i32 @llvm.bswap.i32

void test_store_be_u16(void *p, unsigned short v) { _store_be_u16(p, v); }
// CHECK-LABEL: @test_store_be_u16
// CHECK: call i16 @llvm.bswap.i16

void test_system(void *p) {
  _lgdt(p);
  _sgdt(p);
  _clac();
  _stac();
  _rsm();
}
// CHECK-LABEL: @test_system
// CHECK: "lgdt $(($0)$|[$0]$)"
// CHECK: "sgdt $(($0)$|[$0]$)"
// CHECK: "clac"
// CHECK: "stac"
// CHECK: "rsm"

#if defined(__x86_64__)
unsigned __int64 test_udiv128(unsigned __int64 h, unsigned __int64 l,
                              unsigned __int64 d, unsigned __int64 *r) {
  return _udiv128(h, l, d, r);
}
// CHECK-X64-LABEL: @test_udiv128
// CHECK-X64: asm "div$(q$) $4"

__int64 test_div128(__int64 h, __int64 l, __int64 d, __int64 *r) {
  return _div128(h, l, d, r);
}
// CHECK-X64-LABEL: @test_div128
// CHECK-X64: asm "idiv$(q$) $4"

__int64 test_cvtsd_si64x(__m128d a) { return _mm_cvtsd_si64x(a); }
// CHECK-X64-LABEL: @test_cvtsd_si64x
// CHECK-X64: call i64 @llvm.x86.sse2.cvtsd2si64

__m128i test_setl_epi64(__m128i a) { return _mm_setl_epi64(a); }
// CHECK-X64-LABEL: @test_setl_epi64
// CHECK-X64: insertelement <2 x i64> %a, i64 0, i64 1
#endif
