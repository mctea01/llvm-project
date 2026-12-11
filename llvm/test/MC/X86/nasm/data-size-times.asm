; RUN: llvm-mc --nasm -triple x86_64-pc-linux-gnu -filetype=obj -o %t %s
; RUN: llvm-objdump -s -j .data -j .text %t | FileCheck %s
; A size keyword in a data item sets that item's size, and a non-constant
; TIMES count works for a lone one-byte prefix, as x86inc.asm uses it. The
; bytes match NASM 3.02.
bits 64
section .data
dd dword 5
db byte 1
dw qword 1
dt tword 1.0
dd 1, dword 2
section .text
start: jmp .x
times 10 nop
.x: times ((start-$)>>31)+1 rep
ret
times ((.x-$)>>31)+1 lock
nop

; CHECK-LABEL: Contents of section .text:
; CHECK-NEXT: 0000 eb0a9090 90909090 90909090 c390
; CHECK-LABEL: Contents of section .data:
; CHECK-NEXT: 0000 05000000 01010000 00000000 00000000
; CHECK-NEXT: 0010 00000000 80ff3f01 00000002 000000
