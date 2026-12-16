; RUN: llvm-mc --nasm -triple i386-pc-linux-gnu %s 2>/dev/null | FileCheck %s --check-prefix=ASM
; RUN: llvm-mc --nasm -triple i386-pc-linux-gnu -filetype=obj -o %t.o %s 2>&1 | FileCheck %s --check-prefix=WARN --implicit-check-not=warning:
; RUN: llvm-objdump -d %t.o | FileCheck %s --check-prefix=OBJ
; The encodings of NASM 3.02 that the prefix checks give, in assembly and
; object output.

bits 32
; NASM's Jcc forms all take BND, so with REPNE it gives the emulation: the
; inverted Jcc over a near JMP.
repne jz x
; ASM:      .byte 242
; ASM-NEXT: .byte 117
; ASM-NEXT: .byte 5
; ASM-NEXT: .byte 233
; ASM-NEXT: .long x-[[END:.Ltmp[0-9]+]]
; ASM-NEXT: [[END]]:
; OBJ:      0: f2 75 05 repne jne
; OBJ-NEXT: 3: e9 0d 00 00 00 jmp

; CR8 outside 64-bit mode is reached with LOCK in place of REX.R.
mov eax,cr8
; ASM: lock movl %cr0, %eax
; OBJ: 8: f0 lock
; OBJ-NEXT: 9: 0f 20 c0 movl %cr0, %eax

; The operand-size prefix warns and the instruction keeps its size.
o16 mov eax,ebx
; WARN: prefix-output.asm:[[#@LINE-1]]:5: warning: invalid operand size prefix o16, must be o32
; OBJ: c: 66 89 d8

; A branch hint on anything but Jcc is dropped.
{pt} mov eax,ebx
; WARN: prefix-output.asm:[[#@LINE-1]]:6: warning: invalid branch hint prefix dropped
; OBJ: f: 89 d8

; REP replaces the mandatory prefix of ADDPS, which has none.
rep addps xmm0,xmm1
; WARN: prefix-output.asm:[[#@LINE-1]]:5: warning: invalid prefix rep for instruction, result may be unexpected
; OBJ: 11: f3 0f 58 c1
x:
