; RUN: llvm-mc --nasm -triple x86_64-pc-linux-gnu -filetype=obj -o %t %s
; RUN: llvm-objdump -s -j .data %t | FileCheck %s
; Signed special floating-point constants; bytes match NASM 2.16.01.

section .data
dq -__Infinity__, +__Infinity__, -__QNaN__, -1.5
dd -__?infinity?__, +__NaN__
; CHECK:      0000 00000000 0000f0ff 00000000 0000f07f
; CHECK-NEXT: 0010 00000000 0000f8ff 00000000 0000f8bf
; CHECK-NEXT: 0020 000080ff 0000c07f
