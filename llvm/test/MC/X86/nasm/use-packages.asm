; RUN: llvm-mc --nasm -triple x86_64-pc-linux-gnu -filetype=obj -o %t %s
; RUN: llvm-objdump -s -j .text %t | FileCheck %s
; The altreg, fp, ifunc, vtern and masm packages, %ifusing and %ifusable.
; The bytes match NASM 3.02.
bits 64
%use altreg
%use fp
%use ifunc
%use vtern
%use masm
%ifusing masm
%ifusable vtern
%ifnusable foo
section .text
mov r0l, r3h
mov r5d, r10d
mov r10l, r5b
mov R2W, r7w
mov r7b, r2b
mov r6, r9
mov r16l, r31l
dd Inf, float32(1.5), NaN
dq float64(-2.5)
bf16 -3.1415, NaN, 2000.0, +Inf
db ilog2(8), ILOG2C(9), ilog2f(9)
vpternlogd xmm1, xmm2, xmm3, a | b & c
vpternlogq zmm1{k1}, zmm2, [rax], (b ^ c) & ~a
VPTERNLOGD xmm1, xmm2, xmm3, 0x12
mov eax, dword ptr foo
mov eax, dword ptr flat:foo
mov eax, offset foo
mov ecx, dword ptr [rax+4]
fld st(1)
foo proc
ret
foo endp
bar proc far
ret 8
bar endp
ret
dt tbyte 1.0
%endif
%endif
%endif
end

; CHECK-LABEL: Contents of section .text:
; CHECK-NEXT: 0000 88f84489 d54188ea 6689fa40 88d74c89
; CHECK-NEXT: 0010 ced55488 f8000080 7f0000c0 3f0000c0
; CHECK-NEXT: 0020 7f000000 00000004 c049c0c0 7ffa4480
; CHECK-NEXT: 0030 7f030403 62f36d08 25cbea62 f3ed4925
; CHECK-NEXT: 0040 081462f3 6d0825cb 128b0510 0000008b
; CHECK-NEXT: 0050 050a0000 00b80000 00008b48 04d9c1c3
; CHECK-NEXT: 0060 ca0800c3 00000000 00000080 ff3f
