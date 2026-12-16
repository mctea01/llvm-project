; RUN: llvm-mc --nasm -triple i386-pc-linux-gnu %s 2>/dev/null | FileCheck %s --check-prefix=ASM
; RUN: llvm-mc --nasm -triple i386-pc-linux-gnu -filetype=obj -o %t.o %s 2>&1 | FileCheck %s --check-prefix=WARN --implicit-check-not=warning:
; RUN: llvm-objdump -d %t.o | FileCheck %s --check-prefix=OBJ
; The assembly output of an XRELEASE store assembles back to the same bytes.
; RUN: llvm-mc --nasm -triple i386-pc-linux-gnu %s 2>/dev/null | llvm-mc -triple i386-pc-linux-gnu -show-encoding | FileCheck %s --check-prefix=RT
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
; OBJ-NEXT: 3: e9 14 00 00 00 jmp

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

; XRELEASE on a store to a direct address takes the ModRM form, and is
; printed on the line of the MOV.
xrelease mov [0x1234],eax
; ASM: xrelease movl %eax, 4660
; RT: xrelease movl %eax, 4660 # encoding: [0xf3,0x89,0x05,0x34,0x12,0x00,0x00]
; OBJ: 15: f3 xrelease
; OBJ-NEXT: 16: 89 05 34 12 00 00 movl %eax, 0x1234
x:

; REP written the same as the mandatory prefix is that prefix.
rep addss xmm0,xmm1
; ASM: {{^}}	addss	%xmm1, %xmm0
; RT: {{^}}	addss	%xmm1, %xmm0 # encoding: [0xf3,0x0f,0x58,0xc1]
; OBJ: 1c: f3 0f 58 c1
