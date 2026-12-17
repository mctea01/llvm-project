; RUN: not llvm-mc --nasm -triple x86_64-pc-linux-gnu -I %S/Inputs %s -o /dev/null 2>&1 | FileCheck %s --implicit-check-not=error: --implicit-check-not=note:
; A message from inside a multi-line macro is reported on the line that calls
; the outermost macro, with a note per macro level on the line of its body
; that was being expanded, as NASM 3.02 reports them.

%macro pperr 0
  %error inside pperr
%endmacro
pperr
; CHECK:      macro-location.asm:[[#@LINE-1]]:1: error: inside pperr
; CHECK-NEXT: pperr
; CHECK-NEXT: ^
; CHECK-NEXT: macro-location.asm:[[#@LINE-6]]:3: note: ... from macro `pperr' defined here

%macro foo 0
  add eax
%endmacro
%macro bar 0
  foo
%endmacro
bar
; CHECK:      macro-location.asm:[[#@LINE-1]]:1: error: {{.*}}
; CHECK-NEXT: bar
; CHECK-NEXT: ^
; CHECK-NEXT: macro-location.asm:19:3: note: ... from macro `bar' defined here
; CHECK-NEXT: foo
; CHECK-NEXT: ^
; CHECK-NEXT: macro-location.asm:16:3: note: ... from macro `foo' defined here
; CHECK-NEXT: add eax
; CHECK-NEXT: ^

%include "macro-location.inc"
inc_mac
; CHECK:      macro-location.asm:[[#@LINE-1]]:1: error: {{.*}}
; CHECK:      macro-location.inc:2:3: note: ... from macro `inc_mac' defined here
