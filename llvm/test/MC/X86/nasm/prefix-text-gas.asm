; RUN: llvm-mc --nasm -triple x86_64-pc-linux-gnu %s 2>/dev/null | FileCheck %s --check-prefix=ASM
; RUN: llvm-mc --nasm -triple x86_64-pc-linux-gnu -filetype=obj %s -o %t.o 2>/dev/null
; RUN: llvm-objcopy -O binary --only-section=.text %t.o %t.bin
; RUN: od -An -tx1 -v %t.bin | FileCheck %s --check-prefix=BYTES
; RUN: llvm-mc --nasm -triple x86_64-pc-linux-gnu %s 2>/dev/null | llvm-mc -triple x86_64-pc-linux-gnu -filetype=obj -o %t.rt.o
; RUN: llvm-objcopy -O binary --only-section=.text %t.rt.o %t.rt.bin
; RUN: od -An -tx1 -v %t.rt.bin | FileCheck %s --check-prefix=BYTES
; Assembly output keeps a prefix on the instruction only where GNU as takes
; it there too: LOCK on a lockable instruction, REP and REPNE on a string
; instruction or RET. Elsewhere the prefix is written as a byte before it.

bits 64
lock movsb
; ASM:      .byte 240
; ASM-NEXT: movsb (%rsi), %es:(%rdi)
lock mov [rbx], eax
; ASM-NEXT: .byte 240
; ASM-NEXT: movl %eax, (%rbx)
lock add eax, ebx
; ASM-NEXT: .byte 240
; ASM-NEXT: addl %ebx, %eax
lock add [rbx], eax
; ASM-NEXT: lock addl %eax, (%rbx)
rep call x
; ASM-NEXT: .byte 243
; ASM-NEXT: callq x
bnd call x
; ASM-NEXT: .byte 242
; ASM-NEXT: callq x
bnd je x
; ASM-NEXT: .byte 242
; ASM-NEXT: je x
rep movsb
; ASM-NEXT: rep movsb (%rsi), %es:(%rdi)
x:
rep ret
; ASM:      rep retq

; BYTES:      f0 a4 f0 89 03 f0 01 d8 f0 01 03 f3 e8 0b 00 00
; BYTES-NEXT: 00 f2 e8 05 00 00 00 f2 74 02 f3 a4 f3 c3
