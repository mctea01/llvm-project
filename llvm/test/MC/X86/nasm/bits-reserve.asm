; RUN: llvm-mc --nasm -triple x86_64-pc-linux-gnu -filetype=obj -o %t %s
; RUN: llvm-objdump -s -j .data %t | FileCheck %s
; The section contents match NASM 2.16.01.

; [bits 16] updates __BITS__; ? reserves space in struc and absolute space.
bits 64
[bits 16]
section .data
db __BITS__
struc S
.x db ?
.y dw ?
endstruc
db S_size, S.y
absolute 0x10
q: dd ?
r: db ?
section .data
db q, r

; CHECK:      Contents of section .data:
; CHECK-NEXT:  0000 10030110 14
