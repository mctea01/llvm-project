; RUN: llvm-mc --nasm -triple x86_64-pc-linux-gnu -filetype=obj -I %S/Inputs --nasm-define=EXTRA=0x77 -o %t %s
; RUN: llvm-objdump -s -j .data %t | FileCheck %s
; RUN: llvm-mc --nasm -triple x86_64-pc-linux-gnu -I %S/Inputs --nasm-preprocess-only %s | FileCheck %s --check-prefix=PP
; The section contents match NASM 2.16.01 with -DEXTRA=0x77.

%include "consts.inc"
%include "consts.inc"
%define ADD(a, b) ((a) + (b))
%define SQ(x) ((x) * (x))
%define ALIAS ADD
%assign i 0
%xdefine LATE i
%assign i 5
%defstr NAME hello
%strlen NLEN NAME
%substr FIRST NAME 1
%strcat BOTH NAME, "!"
bits 64
section .data
  db ONE, TWO, ADD(3, 4), SQ(3), ALIAS(1, 2)
  db LATE, NLEN, FIRST
  db BOTH
%if ONE > 0 && TWO == 2
  db 0xaa
%elif 1
  db 0xbb
%else
  db 0xcc
%endif
%ifdef EXTRA
  db EXTRA
%endif
%ifidn 'abc', "abc"
  db 0x11
%endif
%ifidni 'ABC', `abc`
  db 0x12
%endif
%ifidni __OUTPUT_FORMAT__, elf64
  db 0x64
%endif
%assign j 0
%rep 4
  db j
  %assign j j + 1
  %if j == 3
    %exitrep
  %endif
%endrep
  dw __LINE__
  db __BITS__

; CHECK:      Contents of section .data:
; CHECK-NEXT:  0000 01020709 03000568 68656c6c 6f21aa77  .......hhello!.w
; CHECK-NEXT:  0010 11126400 01023200 40                 ..d...2.@

; PP:      TWO equ 2
; PP-NEXT: bits 64
; PP-NEXT: section .data
; PP-NEXT:   db 1, TWO, ((3) + (4)), ((3) * (3)), ((1) + (2))
; PP-NEXT:   db 0, 5, 'h'
; PP-NEXT:   db 'hello!'
; PP-NEXT:   db 0xaa
; PP-NEXT:   db 0x11
; PP-NEXT:   db 0x12
; PP-NEXT:   db 0x64
