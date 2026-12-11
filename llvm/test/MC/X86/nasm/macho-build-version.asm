; RUN: llvm-mc --nasm -triple x86_64-apple-macosx -filetype=obj -o %t %s
; RUN: llvm-objdump --macho --private-headers %t | FileCheck %s
; RUN: llvm-mc --nasm -triple x86_64-apple-macosx -filetype=obj --nasm-define=PRAGMA -o %t2 %s
; RUN: llvm-objdump --macho --private-headers %t2 | FileCheck %s --check-prefix=PRAGMA
; RUN: llvm-mc --nasm -triple x86_64-pc-linux-gnu -filetype=obj --nasm-define=PRAGMA -o /dev/null %s
; RUN: not llvm-mc --nasm -triple x86_64-apple-macosx -filetype=obj --nasm-define=ERR -o /dev/null %s 2>&1 | FileCheck %s --check-prefix=ERR
; BUILD_VERSION and "%pragma macho build_version" write an LC_BUILD_VERSION
; load command, as in NASM 3.02. Other output formats ignore the pragma.

%ifdef ERR
build_version macos, 11.0
; ERR: [[#@LINE-1]]:22: error: malformed version number
build_version amiga, 1, 0
; ERR: [[#@LINE-1]]:15: error: unknown platform `amiga'
%elifdef PRAGMA
%pragma macho build_version iossimulator, 13, 0
; PRAGMA:      cmd LC_BUILD_VERSION
; PRAGMA-NEXT: cmdsize 24
; PRAGMA-NEXT: platform iossimulator
; PRAGMA-NEXT: sdk n/a
; PRAGMA-NEXT: minos 13.0
%else
build_version macos, 10, 14, 1 sdk_version 11, 2
; CHECK:      cmd LC_BUILD_VERSION
; CHECK-NEXT: cmdsize 24
; CHECK-NEXT: platform macos
; CHECK-NEXT: sdk 11.2
; CHECK-NEXT: minos 10.14.1
%endif
section .text
nop
