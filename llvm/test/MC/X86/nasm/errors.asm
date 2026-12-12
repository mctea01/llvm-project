; RUN: not llvm-mc --nasm -triple x86_64-pc-linux-gnu -filetype=obj -o /dev/null %s 2>&1 | FileCheck %s --implicit-check-not=error:

%define TWICE(x) ((x) * 2)
bits 64
section .text
; Errors point at the original line, after macro expansion.
  mov eax, TWICE(
; CHECK-DAG: errors.asm:[[#@LINE-1]]:{{[0-9]+}}: error:
  movx eax, 1
; CHECK-DAG: errors.asm:[[#@LINE-1]]:3: error: invalid instruction mnemonic 'movx'
  mov eax, [rax*3+rbx*3]
; CHECK-DAG: errors.asm:[[#@LINE-1]]:{{[0-9]+}}: error: invalid effective address
  mov eax, [rax*16]
; CHECK-DAG: errors.asm:[[#@LINE-1]]:{{[0-9]+}}: error: invalid effective address: impossible scale
  jmp far byte [rax]
; CHECK-DAG: errors.asm:[[#@LINE-1]]:{{[0-9]+}}: error: invalid operand sizes for instruction
  dd 7%3
; CHECK-DAG: errors.asm:[[#@LINE-1]]:1: error: `%3': not in a macro call
  do 1
; CHECK-DAG: errors.asm:[[#@LINE-1]]:{{[0-9]+}}: error: integer supplied as 128-bit data
bits 32
  a16 mov ecx, [0x1234]
; CHECK-DAG: errors.asm:[[#@LINE-1]]:{{[0-9]+}}: error: an address size override on a memory operand without registers is only supported for moffs forms
%error custom message
; CHECK-DAG: errors.asm:[[#@LINE-1]]:1: error: custom message
+ 1
; CHECK-DAG: errors.asm:[[#@LINE-1]]:1: error: label or instruction expected at start of line
%if 1
; CHECK-DAG: error: expected `%endif' before end of file
