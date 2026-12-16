; RUN: llvm-mc --nasm -triple x86_64-pc-linux-gnu %s | FileCheck %s --check-prefix=ASM
; RUN: llvm-mc --nasm -triple x86_64-pc-linux-gnu -filetype=obj %s -o %t.o
; RUN: llvm-objcopy -O binary --only-section=.text %t.o %t.bin
; RUN: od -An -tx1 -v %t.bin | FileCheck %s --check-prefix=BYTES
; RUN: llvm-mc --nasm -triple x86_64-pc-linux-gnu %s | llvm-mc -triple x86_64-pc-linux-gnu -filetype=obj -o %t.rt.o
; RUN: llvm-objcopy -O binary --only-section=.text %t.rt.o %t.rt.bin
; RUN: od -An -tx1 -v %t.rt.bin | FileCheck %s --check-prefix=BYTES
; Instructions that are relaxed later (a symbolic immediate, a branch) get
; their legacy prefixes in NASM 3.02's order too (segment, address size,
; LOCK, operand size, REP), and the bytes are those of NASM 3.02. O16 and
; O32 on a branch give the operand size, and the short form where the
; target is near, as NASM does.

bits 64
lock add dword [ebx], sym
; ASM:      lock addl $sym, (%ebx)
fs lock add dword [ebx], sym
; ASM-NEXT: .byte 100
; ASM-NEXT: lock addl $sym, (%ebx)
sym equ 5
bits 32
o16 jmp l1
; ASM:      data16 jmp l1
o16 je l1
; ASM-NEXT: data16 je l1
l1:
o16 jmp near l2
; ASM:      data16 {disp32} jmp l2
o16 je near l2
; ASM-NEXT: data16 {disp32} je l2
nop
l2:
bits 16
o32 jmp l3
; ASM:      data32 jmp l3
o32 jne l3
; ASM-NEXT: data32 jne l3
l3:
o32 jmp near l3
; ASM:      {disp32} data32 jmp l3

; BYTES:      67 f0 83 03 05 64 67 f0 83 03 05 66 eb 03 66 74
; BYTES-NEXT: 00 66 e9 06 00 66 0f 84 01 00 90 66 eb 03 66 75
; BYTES-NEXT: 00 66 e9 fa ff ff ff

