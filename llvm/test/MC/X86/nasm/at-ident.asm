; RUN: llvm-mc --nasm -triple x86_64-pc-windows-msvc -filetype=obj -o %t %s
; RUN: llvm-objdump -d -t %t | FileCheck %s
; Identifiers may start with '@', as in NASM 2.16.01.

@feat.00 equ 1
global @feat.00
global @function
section .text
@function: ret
mov eax, @feat.00
x@y: ret
; CHECK-DAG: (scl   2) (nx 0) 0x00000001 @feat.00
; CHECK-DAG: (sec  1){{.*}}(scl   2) (nx 0) 0x00000000 @function
; CHECK-DAG: 0x00000006 x@y
; CHECK-DAG: movl $0x1, %eax
