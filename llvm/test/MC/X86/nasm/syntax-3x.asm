; RUN: llvm-mc --nasm -triple x86_64-pc-linux-gnu -filetype=obj -o %t %s 2>&1 | FileCheck %s --check-prefix=WARN --implicit-check-not=warning:
; RUN: llvm-objdump -s -j .data %t | FileCheck %s --check-prefix=DATA
; RUN: llvm-objdump -d -r -j .text --no-show-raw-insn %t | FileCheck %s
; NASM 3.x syntax: string escapes, [DOLLARHEX], DEFAULT with FS:/GS:,
; __?DEFAULT?__ and the implicit DEFAULT ABS warning. The output matches
; NASM 3.02.

bits 64
section .text
mov eax, [x]
; WARN-DAG: [[#@LINE-1]]:10: warning: implicit DEFAULT ABS is deprecated
mov eax, [x]

default rel
mov eax, [fs:x]
mov eax, [gs:x]
default rel, fs:rel
mov eax, [fs:x]
mov eax, [gs:x]
mov eax, [x]
default abs
mov eax, [x]

section .data
x: db `\o101\d66\^A\^?\^a\x{41}\o{102}\d{67}\u{263a}\U{41}\d999\o8`
dd $10
; WARN-DAG: [[#@LINE-1]]:1: warning: $ prefix for hexadecimal is deprecated
[dollarhex off]
$3: dd $3
[dollarhex on]
%defstr D __?DEFAULT?__
db D

; DATA:      0000 4142017f 01414243 e298ba41 e76f3810  AB...ABC...A.o8.
; DATA-NEXT: 0010 00000000 00000061 62732c66 733a7265  .......abs,fs:re
; DATA-NEXT: 0020 6c2c6773 3a616273 2c6e6f62 6e64     l,gs:abs,nobnd
; CHECK-LABEL: <.text>:
; CHECK-NEXT: movl 0x0, %eax
; CHECK-NEXT: R_X86_64_32S .data
; CHECK-NEXT: movl 0x0, %eax
; CHECK-NEXT: R_X86_64_32S .data
; CHECK-NEXT: movl %fs:0x0, %eax
; CHECK-NEXT: R_X86_64_32S .data
; CHECK-NEXT: movl %gs:0x0, %eax
; CHECK-NEXT: R_X86_64_32S .data
; CHECK-NEXT: movl %fs:(%rip), %eax
; CHECK-NEXT: R_X86_64_PC32 .data-0x4
; CHECK-NEXT: movl %gs:0x0, %eax
; CHECK-NEXT: R_X86_64_32S .data
; CHECK-NEXT: movl (%rip), %eax
; CHECK-NEXT: R_X86_64_PC32 .data-0x4
; CHECK-NEXT: movl 0x0, %eax
; CHECK-NEXT: R_X86_64_32S .data
