; RUN: llvm-mc --nasm -triple x86_64-pc-linux-gnu -filetype=obj -o %t %s
; RUN: llvm-objdump -d --no-show-raw-insn %t | FileCheck %s
; "/" and "%" in an effective address stay unsigned when the value is known
; only after layout, as in NASM 2.16.01: (a-b)/2 is 0x7ffffffffffffffe,
; truncated to the 32-bit displacement.

bits 64
mov eax, [rbx + (a-b)/2]
; CHECK: movl -0x2(%rbx), %eax
mov eax, [rbx + (a-b)//2]
; CHECK: movl -0x1(%rbx), %eax
mov eax, [rbx + (b-a)/2]
; CHECK: movl 0x1(%rbx), %eax
a: nop
nop
nop
b: ret
