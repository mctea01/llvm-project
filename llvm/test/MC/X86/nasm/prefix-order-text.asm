; RUN: llvm-mc --nasm -triple x86_64-pc-linux-gnu %s 2>/dev/null | FileCheck %s --check-prefix=ASM
; RUN: llvm-mc --nasm -triple x86_64-pc-linux-gnu -filetype=obj %s -o %t.o 2>/dev/null
; RUN: llvm-objcopy -O binary --only-section=.text %t.o %t.bin
; RUN: od -An -tx1 -v %t.bin | FileCheck %s --check-prefix=BYTES
; RUN: llvm-mc --nasm -triple x86_64-pc-linux-gnu %s 2>/dev/null | llvm-mc -triple x86_64-pc-linux-gnu -filetype=obj -o %t.rt.o
; RUN: llvm-objcopy -O binary --only-section=.text %t.rt.o %t.rt.bin
; RUN: od -An -tx1 -v %t.rt.bin | FileCheck %s --check-prefix=BYTES
; The assembly output gives back the bytes of the object output, which are
; those of NASM 3.02: legacy prefixes in NASM's order (segment, address
; size, LOCK, operand size, REP/REPNE, REX) whatever order they are written
; in. A prefix the printed instruction would put elsewhere is written as a
; byte; LOCK stays on the instruction where it can, and REP or REPNE only
; where GNU as also takes it. An instruction without fixups whose prefixes
; no printed form can order is written as its bytes, with the source line
; as a comment.

bits 64
rep lock add [rbx], eax
; ASM:      .byte 240
; ASM-NEXT: .byte 243
; ASM-NEXT: addl %eax, (%rbx)
fs rep lock add [rbx], eax
; ASM-NEXT: .byte 100
; ASM-NEXT: .byte 240
; ASM-NEXT: .byte 243
; ASM-NEXT: addl %eax, (%rbx)
xacquire lock add [rbx], eax
; ASM-NEXT: .byte 240
; ASM-NEXT: .byte 242
; ASM-NEXT: addl %eax, (%rbx)
lock add word [ebx], ax
; ASM-NEXT: .byte 103
; ASM-NEXT: .byte 240
; ASM-NEXT: .byte 102
; ASM-NEXT: .byte 1
; ASM-NEXT: .byte 3
lock inc word [rax]
; ASM-NEXT: .byte 240
; ASM-NEXT: incw (%rax)
lock add [rbx], eax
; ASM-NEXT: lock addl %eax, (%rbx)
rep movsb
; ASM-NEXT: rep movsb (%rsi), %es:(%rdi)
rep movsw
; ASM-NEXT: .byte 102 # rep movsw
; ASM-NEXT: .byte 243
; ASM-NEXT: .byte 165
o64 rep movsb
; ASM-NEXT: .byte 243
; ASM-NEXT: .byte 72
; ASM-NEXT: movsb (%rsi), %es:(%rdi)
a32 rep movsb
; ASM-NEXT: .byte 103
; ASM-NEXT: rep movsb (%rsi), %es:(%rdi)
rep add [rbx], eax
; ASM-NEXT: .byte 243
; ASM-NEXT: addl %eax, (%rbx)
xrelease mov [rbx], eax
; ASM-NEXT: xrelease movl %eax, (%rbx)
; REP in place of the mandatory prefix replaces it.
repne addss xmm0, xmm1
; ASM-NEXT: .byte 242
; ASM-NEXT: .byte 15
; ASM-NEXT: .byte 88
; ASM-NEXT: .byte 193
; The operand-size prefix warns and is kept, after the address size.
o16 add [ebx], eax
; ASM-NEXT: .byte 103
; ASM-NEXT: .byte 102
; ASM-NEXT: .byte 1
; ASM-NEXT: .byte 3

; A store of the accumulator to a direct address keeps the ModRM form with
; xacquire/xrelease, which only a printed XRELEASE without a segment gives.
bits 32
xacquire mov [0x1234], eax
; ASM:      .byte 242
; ASM-NEXT: .byte 137
; ASM-NEXT: .byte 5
; ASM-NEXT: .byte 52
; ASM-NEXT: .byte 18
; ASM-NEXT: .byte 0
; ASM-NEXT: .byte 0
xrelease mov [0x1234], eax
; ASM-NEXT: xrelease movl %eax, 4660
xrelease mov [fs:0x1234], eax
; ASM-NEXT: .byte 100
; ASM-NEXT: .byte 243
; ASM-NEXT: .byte 137

; BYTES:      f0 f3 01 03 64 f0 f3 01 03 f0 f2 01 03 67 f0 66
; BYTES-NEXT: 01 03 f0 66 ff 00 f0 01 03 f3 a4 66 f3 a5 f3 48
; BYTES-NEXT: a4 67 f3 a4 f3 01 03 f3 89 03 f2 0f 58 c1 67 66
; BYTES-NEXT: 01 03 f2 89 05 34 12 00 00 f3 89 05 34 12 00 00
; BYTES-NEXT: 64 f3 89 05 34 12 00 00
