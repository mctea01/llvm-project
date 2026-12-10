; RUN: llvm-mc --nasm -triple x86_64-pc-linux-gnu -filetype=obj -o %t %s
; RUN: llvm-objdump -s -j .data %t | FileCheck %s
; RUN: llvm-mc --nasm -triple x86_64-pc-linux-gnu --nasm-preprocess-only %s | FileCheck %s --check-prefix=PP
; The section contents match NASM 2.16.01.

; AT fields are measured from the structure symbol, so a nonzero origin
; does not shift them.
struc S, -8
.a: resq 1
.b: resq 1
endstruc
section .data
istruc S
at S.a, dq 1
at S.b, dq 2
iend

; Strings built by the preprocessor keep control characters escaped.
%strcat MSG `hello\n`, 'wor`ld'
db MSG
%substr C `a\tb`, 2, 1
db C

; CHECK:      Contents of section .data:
; CHECK-NEXT:  0000 01000000 00000000 02000000 00000000  ................
; CHECK-NEXT:  0010 68656c6c 6f0a776f 72606c64 09        hello.wor`ld.

; PP: db `hello\x0awor\`ld`
; PP: db `\x09`
