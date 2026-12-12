; RUN: llvm-mc --nasm -triple i386-pc-linux-gnu -filetype=obj -o %t %s
; RUN: llvm-objdump -s -j .text %t | FileCheck %s
; RUN: llvm-mc --nasm -triple x86_64-pc-linux-gnu --nasm-define=B64 -filetype=obj -o %t64 %s 2>&1 | FileCheck %s --check-prefix=WARN
; RUN: llvm-objdump -d %t64 | FileCheck %s --check-prefix=B64
; The encodings match NASM 2.16.01.

%ifndef B64
; [dword addr] in 16-bit code and [word addr] in 32-bit code set the
; address size of a register-free operand.
bits 16
mov ax, [word 0x1234]
mov ax, [dword 0x12345678]
bits 32
mov eax, [word 0x1234]
mov [word 0x10], eax
mov eax, [dword 0x1234]
; CHECK:      0000 a1341267 a1785634 1267a134 1267a310
; CHECK-NEXT:  0010 00a13412 0000
%else
; [dword addr] in 64-bit code is a sign-extended disp32.
bits 64
mov eax, [dword 0x1234]
mov al, [dword 0x80000000]
; WARN: :[[#@LINE-1]]:9: warning: dword data exceeds bounds
; B64:      8b 04 25 34 12 00 00
; B64-NEXT: 8a 04 25 00 00 00 80
%endif
