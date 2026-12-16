; RUN: llvm-mc --nasm -triple i386-pc-linux-gnu %s | FileCheck %s --check-prefix=ASM
; RUN: llvm-mc --nasm -triple i386-pc-linux-gnu -filetype=obj %s -o %t.o
; RUN: llvm-objcopy -O binary --only-section=.text %t.o %t.bin
; RUN: od -An -tx1 -v %t.bin | FileCheck %s --check-prefix=BYTES
; RUN: llvm-mc --nasm -triple i386-pc-linux-gnu %s | llvm-mc -triple i386-pc-linux-gnu -filetype=obj -o %t.rt.o
; RUN: llvm-objcopy -O binary --only-section=.text %t.rt.o %t.rt.bin
; RUN: od -An -tx1 -v %t.rt.bin | FileCheck %s --check-prefix=BYTES
; A ModRM operand without registers takes the other address size, from an
; A16 or A32 prefix or a WORD or DWORD displacement size, as in NASM 3.02:
; a disp16 address after 0x67 in 32-bit mode, a disp32 one in 16-bit mode.
; ADDR32 is not taken in 16-bit mode, so the text output there is .byte.

bits 32
add eax, [word 0x12]
; ASM:      addr16 addl 18, %eax
a16 mov ecx, [0x1234]
; ASM-NEXT: addr16 movl 4660, %ecx
a16 add ecx, [0x1234]
; ASM-NEXT: addr16 addl 4660, %ecx
mov [word 0x12], eax
; ASM-NEXT: addr16 movl %eax, 18
lea eax, [word 5]
; ASM-NEXT: addr16 leal 5, %eax
bits 16
add ax, [dword 0x12]
; ASM:      .byte 103 # add ax, [dword 0x12]
a32 add cx, [0x1234]
; ASM:      .byte 103 # a32 add cx, [0x1234]
fs add ax, [dword 0x12345]
; ASM:      .byte 100 # fs add ax, [dword 0x12345]

; BYTES:      67 03 06 12 00 67 8b 0e 34 12 67 03 0e 34 12 67
; BYTES-NEXT: a3 12 00 67 8d 06 05 00 67 03 05 12 00 00 00 67
; BYTES-NEXT: 03 0d 34 12 00 00 64 67 03 05 45 23 01 00
