// GNU/ELF assembly for AArch64 Linux assembles for MSVC COFF targets.
// RUN: llvm-mc -triple aarch64-pc-windows-msvc -filetype=obj %s -o %t.obj
// RUN: llvm-readobj --sections %t.obj | FileCheck %s
// CHECK: Name: .rdata
// CHECK: Name: .text$foo
// CHECK:   IMAGE_SCN_MEM_EXECUTE

        .section .rodata
        .word 1
        .section .text.foo,"ax",%progbits
        .type f, %function
f:
        ret
        .size f, .-f
