; RUN: llvm-mc --nasm -triple x86_64-pc-linux-gnu -filetype=obj -o %t %s
; RUN: llvm-objdump -dr %t | FileCheck %s
; The encoding and relocations match NASM 2.16.01.

bits 64
default rel
extern foo, ext
section .text
; A RIP-relative "wrt ..got" is R_X86_64_GOTPCREL (not relaxable).
mov rax, [rel foo wrt ..got]
mov rax, [foo wrt ..got]
; CHECK:      48 8b 05 00 00 00 00
; CHECK-NEXT: R_X86_64_GOTPCREL foo-0x4
; CHECK:      48 8b 05 00 00 00 00
; CHECK-NEXT: R_X86_64_GOTPCREL foo-0x4

; SHORT keeps the 2-byte form.
back: jmp short fwd
jz short back
jnz short fwd
jmp short ext
jc fwd
fwd: ret
; CHECK:      eb 08
; CHECK-NEXT: 74 fc
; CHECK-NEXT: 75 04
; CHECK-NEXT: eb 00
; CHECK-NEXT: R_X86_64_PC8 ext-0x1
; CHECK-NEXT: 72 00
