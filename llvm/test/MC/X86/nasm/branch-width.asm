; RUN: llvm-mc --nasm -triple i386-pc-linux-gnu -filetype=obj -o %t %s
; RUN: llvm-objdump -s -j .text %t | FileCheck %s
; RUN: llvm-mc --nasm -triple x86_64-pc-linux-gnu -filetype=obj --nasm-define=B64 -o %t64 %s
; RUN: llvm-objdump -s -j .text %t64 | FileCheck %s --check-prefix=B64
; RUN: not llvm-mc --nasm -triple i386-pc-linux-gnu -filetype=obj --nasm-define=ERR -o /dev/null %s 2>&1 | FileCheck %s --check-prefix=ERR
; An explicit operand size on a direct JMP or CALL selects the displacement
; width and is never relaxed; bytes match NASM 2.16.01.

%ifdef ERR
bits 32
jz word t
; ERR: [[#@LINE-1]]:4: error: mismatch in operand sizes
jmp byte t
; ERR: [[#@LINE-1]]:5: error: mismatch in operand sizes
jmp qword t
; ERR: [[#@LINE-1]]:5: error: instruction not supported in 32-bit mode
t: ret
%elifdef B64
bits 64
jmp qword t
call qword t
jmp t
t: ret
; B64: 0000 e9070000 00e80200 0000eb00 c3
%else
bits 32
jmp dword t
jmp word t
call word t
call dword t
jmp t
bits 16
jmp word t
call word t
jmp dword t
call dword t
t: ret
; CHECK:      0000 e9210000 0066e91d 0066e819 00e81400
; CHECK-NEXT: 0010 0000eb12 e90f00e8 0c0066e9 06000000
; CHECK-NEXT: 0020 66e80000 0000c3
%endif
