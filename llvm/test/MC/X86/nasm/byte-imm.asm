; RUN: llvm-mc --nasm -triple x86_64-pc-linux-gnu -filetype=obj -o %t %s 2>&1 | FileCheck %s --check-prefix=WARN
; RUN: llvm-objdump -d %t | FileCheck %s
; RUN: not llvm-mc --nasm -triple x86_64-pc-linux-gnu -filetype=obj --nasm-define=ERR -o /dev/null %s 2>&1 | FileCheck %s --check-prefix=ERR
; The encodings match NASM 2.16.01.

bits 64
section .text
; BYTE sizes an unsized memory operand and selects the sign-extended imm8.
mov [rax], byte 1
add eax, byte 255
; WARN: :[[#@LINE-1]]:10: warning: signed byte value exceeds bounds
add eax, byte -1
add [rax], byte 5
add qword [rax], byte 5
imul eax, ebx, byte 3
add al, byte 1
; CHECK:      c6 00 01
; CHECK-NEXT: 83 c0 ff
; CHECK-NEXT: 83 c0 ff
; CHECK-NEXT: 80 00 05
; CHECK-NEXT: 48 83 00 05
; CHECK-NEXT: 6b c3 03
; CHECK-NEXT: 04 01

; DWORD on a 64-bit operand keeps the sign-extended imm32 form; only an
; unsized or QWORD immediate is shrunk to "mov r32, imm".
section .text
mov rax, dword 0xffffffff
; WARN: :[[#@LINE-1]]:10: warning: signed dword immediate exceeds bounds
mov rax, dword 5
mov rax, qword 5
mov rax, 0xffffffff
mov qword [rax], dword 0xffffffff
; WARN: :[[#@LINE-1]]:18: warning: signed dword immediate exceeds bounds
; CHECK-NEXT: 48 c7 c0 ff ff ff ff
; CHECK-NEXT: 48 c7 c0 05 00 00 00
; CHECK-NEXT: b8 05 00 00 00
; CHECK-NEXT: b8 ff ff ff ff
; CHECK-NEXT: 48 c7 00 ff ff ff ff

%ifdef ERR
extern s
add eax, byte s
; ERR: :[[#@LINE-1]]:10: error: a relocatable BYTE immediate is only supported with 8-bit operands
%endif
