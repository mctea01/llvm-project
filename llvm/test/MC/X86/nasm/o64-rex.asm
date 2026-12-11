; RUN: llvm-mc --nasm -triple x86_64-pc-linux-gnu -filetype=obj -o %t %s 2>&1
; RUN: llvm-objdump -dr %t | FileCheck %s
; The encodings match NASM 3.02: O64 sets REX.W in the instruction REX, and
; adds none to instructions whose operand size is already 64 bits (NASM
; 2.16.01 wrote 48 eb 00 for "o64 jmp x").

bits 64
o64 fxsave [r8]
o64 fxsave [rax]
o64 nop
o64 mov eax, [r8]
o64 lodsd
o64 fxsave [rel foo]
foo: o64 xsave [r9+r10*2]
o64 rep lodsd
o64 add eax, 1
o64 jmp x
x: o64 mov eax, [rel x]

; CHECK:      49 0f ae 00
; CHECK-NEXT: 48 0f ae 00
; CHECK-NEXT: 48 90
; CHECK-NEXT: 49 8b 00
; CHECK-NEXT: 48 ad
; CHECK-NEXT: 48 0f ae 05 00 00 00 00
; CHECK:      4b 0f ae 24 51
; CHECK-NEXT: f3 48 ad
; CHECK-NEXT: 48 83 c0 01
; CHECK-NEXT: eb 00
; CHECK:      48 8b 05 f9 ff ff ff

; "o64 mov rax, 1" still shrinks to "mov eax, 1", without REX.W, as in NASM
; 2.16.01. NASM 3.02 writes 48 b8 01 00 00 00, a MOV with a 64-bit immediate
; that is cut short, so that is not followed.
section .text
o64 mov rax, 1
o64 mov rax, -1
; CHECK:      b8 01 00 00 00
; CHECK-NEXT: 48 c7 c0 ff ff ff ff
