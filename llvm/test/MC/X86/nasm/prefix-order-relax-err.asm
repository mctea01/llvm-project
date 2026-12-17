; RUN: not llvm-mc --nasm -triple x86_64-pc-linux-gnu %s -o /dev/null 2>&1 | FileCheck %s --check-prefix=ERR
; RUN: llvm-mc --nasm -triple x86_64-pc-linux-gnu -filetype=obj %s -o %t.o
; RUN: llvm-objcopy -O binary --only-section=.text %t.o %t.bin
; RUN: od -An -tx1 -v %t.bin | FileCheck %s --check-prefix=BYTES
; No printed form puts these prefixes in NASM's order (66 f3, and f0 after
; 66), and the immediate needs a fixup.
bits 64
rep add word [rbx], sym2
; ERR: :[[#@LINE-1]]:5: error: instruction is only supported in object output
lock add word [ebx], sym2
; ERR: :[[#@LINE-1]]:6: error: instruction is only supported in object output
sym2 equ 5
; The object output has NASM 3.02's bytes.
; BYTES: 66 f3 83 03 05 67 f0 66 83 03 05
