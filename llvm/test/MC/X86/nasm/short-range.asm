; RUN: not llvm-mc --nasm -triple x86_64-pc-linux-gnu -filetype=obj -o /dev/null %s 2>&1 | FileCheck %s
; NASM 2.16.01 rejects an explicit SHORT branch that does not reach.

bits 64
section .text
jmp short target
; CHECK: [[#@LINE-1]]:11: error: value of 200 is too large for field of 1 byte
times 200 db 0
target: ret
