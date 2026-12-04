// clang invoked as "as" or "<triple>-as" behaves like a GNU assembler.
// REQUIRES: x86-registered-target
// UNSUPPORTED: system-windows
// UNSUPPORTED: llvm-driver

// RUN: rm -rf %t && mkdir -p %t
// RUN: ln -s %clang %t/as
// RUN: ln -s %clang %t/x86_64-pc-windows-msvc-as

// RUN: %t/x86_64-pc-windows-msvc-as --64 -Qy --noexecstack -o %t/out.obj %s -### 2>&1 \
// RUN:   | FileCheck --check-prefix=CMD %s
// CMD: "-cc1as"
// CMD-SAME: "-triple" "x86_64-pc-windows-msvc
// CMD-SAME: "-filetype" "obj"
// CMD-SAME: "-o" "{{.*}}out.obj"
// CMD-NOT: Qy

// --noexecstack is forwarded for ELF targets.
// RUN: ln -s %clang %t/x86_64-linux-gnu-as
// RUN: %t/x86_64-linux-gnu-as --noexecstack -o %t/out.o %s -### 2>&1 \
// RUN:   | FileCheck --check-prefix=NOEXEC %s
// NOEXEC: "-cc1as"
// NOEXEC-SAME: "-mnoexecstack"

// Default output is a.out and the default input is stdin.
// RUN: %t/x86_64-pc-windows-msvc-as -### 2>&1 < %s | FileCheck --check-prefix=DEF %s
// DEF: "-cc1as"
// DEF-SAME: "-o" "a.out"
// DEF-SAME: "-"

// Defaults go before the end-of-options marker; later arguments are inputs.
// RUN: cp %s %t/-dash.s
// RUN: cd %t && %t/x86_64-pc-windows-msvc-as -### -- -dash.s 2>&1 \
// RUN:   | FileCheck --check-prefix=DASHDASH %s
// DASHDASH: "-cc1as"
// DASHDASH-SAME: "-o" "a.out"
// DASHDASH-SAME: "-dash.s"

// Joined -o is honored and no default a.out is added.
// RUN: %t/x86_64-pc-windows-msvc-as -o%t/joined.obj %s -### 2>&1 \
// RUN:   | FileCheck --check-prefix=JOINED %s
// JOINED: "-cc1as"
// JOINED-SAME: "-o" "{{.*}}joined.obj"
// JOINED-NOT: a.out

// --defsym and debug options are mapped.
// RUN: %t/x86_64-pc-windows-msvc-as --defsym FOO=1 --gdwarf-5 -o %t/out.obj %s -### 2>&1 \
// RUN:   | FileCheck --check-prefix=MAP %s
// MAP: "-cc1as"
// MAP-SAME: "-dwarf-version=5"
// MAP-SAME: "{{-?}}-defsym" "FOO=1"

// -msyntax selects the integrated assembler syntax.
// RUN: %t/x86_64-pc-windows-msvc-as -msyntax=intel -mnaked-reg -o %t/out.obj %s -### 2>&1 \
// RUN:   | FileCheck --check-prefix=INTEL %s
// INTEL: "-cc1as"
// INTEL-SAME: "-mllvm" "-x86-asm-syntax=intel"
// INTEL-NOT: naked-reg

// GNU style source for Linux assembles into a COFF object.
// RUN: %t/x86_64-pc-windows-msvc-as --64 -o %t/out.obj %s
// RUN: llvm-readobj --sections %t/out.obj | FileCheck --check-prefix=OBJ %s
// OBJ: Format: COFF-x86-64
// OBJ: Name: .text
// OBJ: Name: .rdata

// The plain name uses the default target.
// RUN: %t/as -### -c %s 2>&1 | FileCheck --check-prefix=PLAIN %s
// PLAIN: "-cc1as"

        .text
        .globl  answer
        .type   answer, @function
answer:
        movl    $42, %eax
        ret
        .size   answer, .-answer

        .section .rodata
msg:    .asciz  "hello"

        .ident  "test"
        .section .note.GNU-stack,"",@progbits
