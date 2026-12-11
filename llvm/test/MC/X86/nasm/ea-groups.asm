; RUN: llvm-mc --nasm -triple x86_64-pc-linux-gnu -filetype=obj -o %t %s
; RUN: llvm-objdump -dr %t | FileCheck %s
; The encodings and relocations match NASM 2.16.01.

; Parenthesized groups with registers are part of the effective address.
bits 64
extern sym
lea rax, [rbx + (rcx*4)]
lea rax, [rbx + (rcx*4) + 8]
lea rax, [rbx + (2+3)*4]
lea rax, [(rbx)]
lea rax, [(rcx+8)*2 + rbx]
lea rax, [2*(rcx+1)]
lea rax, [(rcx*2)*2+(1<<3)]
lea rax, [rbx+(rcx)*1]
lea rax, [rbx + (rcx+sym)]
lea rax, [rbx + (sym+rcx*8) - 4]
mov eax, [rbx + (1 ? 4 : 8)]
mov eax, [rbx + (3 == 3)]
mov rax, strict qword 1
mov rax, qword 1
mov rcx, strict qword -1

; CHECK:      48 8d 04 8b
; CHECK-NEXT: 48 8d 44 8b 08
; CHECK-NEXT: 48 8d 43 14
; CHECK-NEXT: 48 8d 03
; CHECK-NEXT: 48 8d 44 4b 10
; CHECK-NEXT: 48 8d 44 09 02
; CHECK-NEXT: 48 8d 04 8d 08 00 00 00
; CHECK-NEXT: 48 8d 04 0b
; CHECK-NEXT: 48 8d 84 0b 00 00 00 00
; CHECK-NEXT: R_X86_64_32S	sym
; CHECK-NEXT: 48 8d 84 cb 00 00 00 00
; CHECK-NEXT: R_X86_64_32S	sym-0x4
; CHECK-NEXT: 8b 43 04
; CHECK-NEXT: 8b 43 01
; CHECK-NEXT: 48 b8 01 00 00 00 00 00 00 00
; CHECK-NEXT: b8 01 00 00 00
; CHECK-NEXT: 48 b9 ff ff ff ff ff ff ff ff
