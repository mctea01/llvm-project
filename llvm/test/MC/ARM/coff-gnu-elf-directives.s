// Executable ELF-form sections keep the Thumb marker on ARM COFF.
// RUN: llvm-mc -triple thumbv7-pc-windows-msvc -filetype=obj %s -o %t.obj
// RUN: llvm-readobj --sections %t.obj | FileCheck %s
// REQUIRES: arm-registered-target

        .section .text.foo,"ax",%progbits
        .thumb
        bx      lr

// CHECK:      Name: .text$foo
// CHECK:        IMAGE_SCN_CNT_CODE
// CHECK:        IMAGE_SCN_MEM_16BIT
// CHECK:        IMAGE_SCN_MEM_EXECUTE
