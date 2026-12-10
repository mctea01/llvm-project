; RUN: not llvm-mc --nasm -triple x86_64-pc-linux-gnu -filetype=obj -o /dev/null %s 2>&1 | FileCheck %s --implicit-check-not=error:
; A bracketed directive missing its `]' is diagnosed at the end of the line.

bits 64
[common foo 8 near
; CHECK: :[[#@LINE-1]]:19: error: expected ']'
[section .data
; CHECK: :[[#@LINE-1]]:15: error: expected ']'
[extern bar:function
; CHECK: :[[#@LINE-1]]:21: error: expected ']'
[common baz 4
; CHECK: :[[#@LINE-1]]:14: error: expected ']'
