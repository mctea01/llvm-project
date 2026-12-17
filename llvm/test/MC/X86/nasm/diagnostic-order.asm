; RUN: not llvm-nasm -f bin %s -o /dev/null 2>&1 | FileCheck %s --implicit-check-not=error: --implicit-check-not=warning:
; RUN: not llvm-nasm -f bin -DB32 %s -o /dev/null 2>&1 | FileCheck %s --check-prefix=B32 --implicit-check-not=error: --implicit-check-not=warning:

; Diagnostics come in NASM 3.02's order, and an instruction that NASM
; cannot match gets no other diagnostic.

%ifndef B32
bits 64
; CHECK: [[#@LINE+1]]: error: instruction not supported in 64-bit mode
lock o16 jmp lbl
; CHECK: [[#@LINE+1]]: error: instruction not supported in 64-bit mode
lock o16 call lbl
; CHECK: [[#@LINE+2]]: error: impossible combination of address sizes
; CHECK-NEXT: [[#@LINE+1]]: error: nobnd prefix is not allowed
a16 nobnd add [rbx], eax
; CHECK: [[#@LINE+2]]: error: impossible combination of address sizes
; CHECK-NEXT: [[#@LINE+1]]: error: bnd prefix is not allowed
a16 bnd add [rbx], eax
; CHECK: [[#@LINE+3]]: error: impossible combination of address sizes
; CHECK-NEXT: [[#@LINE+2]]: warning: invalid operand size prefix o16, must be o32
; CHECK-NEXT: [[#@LINE+1]]: error: 16-bit addressing is not supported in 64-bit mode
lock a16 o16 add [rbx], eax
%else
bits 32
; B32: [[#@LINE+1]]: error: instruction not supported in 32-bit mode
repne o64 call lbl
; B32: [[#@LINE+1]]: error: instruction not supported in 32-bit mode
repne o64 jmp lbl
; B32: [[#@LINE+1]]: error: repne prefix is not allowed
repne o64 ret
%endif
lbl: nop
