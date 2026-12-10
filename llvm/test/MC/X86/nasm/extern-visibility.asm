; RUN: llvm-mc --nasm -triple x86_64-pc-linux-gnu -filetype=obj -o %t %s
; RUN: llvm-readelf -s %t | FileCheck %s
; Matches NASM 2.16.01: extern keeps visibility and binding attributes.

extern foo:hidden
extern bar:protected
extern baz:weak
section .text
call foo
call bar
call baz

; CHECK-DAG: NOTYPE  GLOBAL HIDDEN    UND foo
; CHECK-DAG: NOTYPE  GLOBAL PROTECTED UND bar
; CHECK-DAG: NOTYPE  WEAK   DEFAULT   UND baz
