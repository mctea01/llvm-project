; RUN: llvm-mc --nasm -triple x86_64-pc-linux-gnu -filetype=obj -o %t %s
; RUN: llvm-objdump -s -j .data %t | FileCheck %s
; The section contents match NASM 2.16.01.

; Unsigned / and % after layout with divisors near and above 2^63.
section .data
dq ($-$$+0x8000000000000000) / 0x7fffffffffffffff
dq ($-$$+0x8000000000000000) % 0x7fffffffffffffff
dq ($-$$+0xfffffffffffffff0) / 3
dq ($-$$+0xfffffffffffffff0) % 3
dq ($-$$+7) / 2
dq ($-$$+0x8000000000000001) / 0x8000000000000000
dq ($-$$+0x8000000000000001) % 0x8000000000000000
dq ($-$$+5) % 0x8000000000000000

; CHECK:      Contents of section .data:
; CHECK-NEXT:  0000 01000000 00000000 09000000 00000000
; CHECK-NEXT:  0010 00000000 00000000 02000000 00000000
; CHECK-NEXT:  0020 13000000 00000000 01000000 00000000
; CHECK-NEXT:  0030 31000000 00000000 3d000000 00000000
