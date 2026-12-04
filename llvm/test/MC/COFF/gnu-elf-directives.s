// GNU/ELF assembly written for Linux assembles for MSVC COFF targets.
// RUN: llvm-mc -triple x86_64-pc-windows-msvc -filetype=obj %s -o %t.obj
// RUN: llvm-readobj --sections --symbols %t.obj | FileCheck %s

// MinGW keeps the GNU as for PE section names.
// RUN: echo '.section .rodata' > %t.mingw.s
// RUN: llvm-mc -triple x86_64-w64-mingw32 -filetype=obj %t.mingw.s -o %t.mingw.obj
// RUN: llvm-readobj --sections %t.mingw.obj | FileCheck --check-prefix=MINGW %s

        .text
        .globl  func
        .type   func, @function
        .hidden func
func:
        ret
        .size   func, .-func

        .section .text.hot,"ax",@progbits
hot:
        ret

        .section .rodata
ro:     .long   1

        .section .rodata.cst16,"aM",@progbits,16
cst:    .quad   1, 2

        .section .data.local,"aw",@progbits
dat:    .long   2

        .section .bss.zero,"aw",@nobits
zero:   .zero   8

        .section .data.rel.ro,"aw",@progbits
relro:  .quad   func

        .section .rodata.plain,"a"
plain:  .long   3

        .section .bss.notype,"aw"
notype: .zero   4

        .section .patch,"awx",@progbits
patch:  ret

        .section .text.cd,"xr",discard,cdsym
        .globl  cdsym
cdsym:  ret

        .section .text.u,"xr",unique,1
u1:     ret
        .section .text.u,"xr",unique,2
u2:     ret
        .section .bss.u,"bw",unique,3
        .zero   4

        .section .data.shared,"ds"
        .long   1
        .section .rodata.coff,"dr"
        .long   2

        .p2align 4
        .ident  "GCC: (GNU) 14"
        .version "01.01"
        .section .note.GNU-stack,"",@progbits

// CHECK:      Name: .text
// CHECK:      Name: .text$hot
// CHECK:        IMAGE_SCN_CNT_CODE
// CHECK:        IMAGE_SCN_MEM_EXECUTE
// CHECK:      Name: .rdata
// CHECK:        IMAGE_SCN_CNT_INITIALIZED_DATA
// CHECK-NOT:    IMAGE_SCN_MEM_WRITE
// CHECK:      Name: .rdata$cst16
// CHECK:        IMAGE_SCN_MEM_READ
// CHECK-NOT:    IMAGE_SCN_MEM_WRITE
// CHECK:      Name: .data$local
// CHECK:        IMAGE_SCN_MEM_WRITE
// CHECK:      Name: .bss$zero
// CHECK:        IMAGE_SCN_CNT_UNINITIALIZED_DATA
// CHECK:      Name: .rdata$rel.ro
// CHECK:      Name: .rdata$plain
// CHECK:        IMAGE_SCN_CNT_INITIALIZED_DATA
// CHECK-NOT:    IMAGE_SCN_MEM_WRITE
// CHECK:      Name: .bss$notype
// CHECK:        IMAGE_SCN_CNT_UNINITIALIZED_DATA
// CHECK:      Name: .patch
// CHECK:        IMAGE_SCN_CNT_CODE
// CHECK:        IMAGE_SCN_MEM_EXECUTE
// CHECK:        IMAGE_SCN_MEM_READ
// CHECK:        IMAGE_SCN_MEM_WRITE
// CHECK:      Name: .text.cd
// CHECK:        IMAGE_SCN_LNK_COMDAT
// CHECK:      Name: .text.u
// CHECK:        IMAGE_SCN_CNT_CODE
// CHECK:      Name: .text.u
// CHECK:        IMAGE_SCN_CNT_CODE
// CHECK:      Name: .bss.u
// CHECK:        IMAGE_SCN_CNT_UNINITIALIZED_DATA
// CHECK:      Name: .data.shared
// CHECK:        IMAGE_SCN_MEM_SHARED
// CHECK:        IMAGE_SCN_MEM_WRITE
// CHECK:      Name: .rodata.coff
// CHECK:        IMAGE_SCN_CNT_INITIALIZED_DATA
// CHECK-NOT:  Name: .note
// CHECK:      Name: func

// MINGW: Name: .rodata
