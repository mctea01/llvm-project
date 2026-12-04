// RUN: not llvm-mc -triple i386-pc-win32 -filetype=obj %s 2>&1 | FileCheck %s --check-prefixes=CHECK,MSVC
// RUN: not llvm-mc -triple x86_64-pc-win32 -filetype=obj %s 2>&1 | FileCheck %s --check-prefixes=CHECK,MSVC
// RUN: not llvm-mc -triple x86_64-w64-mingw32 -filetype=obj %s 2>&1 | FileCheck %s --check-prefixes=CHECK,MINGW

// CHECK: error: conflicting section flags 'b' and 'd'
.section s_db,"db"; .long 1

// CHECK: error: conflicting section flags 'b' and 'd'
.section s_bd,"bd"; .long 1

// MSVC environments accept the GNU/ELF "@type" suffix (GNU assembly
// compatibility); MinGW keeps rejecting it.
// MINGW: error: expected comdat type such as 'discard' or 'largest' after protection bits
// MSVC-NOT: error: expected comdat type
.section .stack, "w", @nobits
