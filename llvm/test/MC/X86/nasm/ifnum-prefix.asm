; RUN: llvm-mc --nasm -triple x86_64-pc-linux-gnu -filetype=obj -o %t %s 2>/dev/null
; RUN: llvm-objdump -s -j .text %t | FileCheck %s
; The section contents match NASM 2.16.01.

; %ifnum accepts signed numbers; a prefix alone on a line is emitted there.
bits 64
section .text
%assign n -3
%ifnum -1
db 1
%endif
%ifnum +1
db 2
%endif
%ifnum n
db 3
%endif
%ifnum - 1
db 4
%endif
%ifnum -x
db 5
%endif
a32
db 0x90
mov ecx, [0x80000000]
o16
db 0x91

; CHECK:      Contents of section .text:
; CHECK-NEXT:  0000 01020304 67908b0c 25000000 806691
