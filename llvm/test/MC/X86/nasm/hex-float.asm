; RUN: llvm-mc --nasm -triple x86_64-pc-linux-gnu -filetype=obj -o %t %s
; RUN: llvm-objdump -s -j .data %t | FileCheck %s
; RUN: not llvm-mc --nasm -triple x86_64-pc-linux-gnu -filetype=obj --nasm-define=ERR -o /dev/null %s 2>&1 | FileCheck %s --check-prefix=ERR
; Hexadecimal floats with only an exponent or only a fraction; bytes and the
; %ifnum result match NASM 2.16.01.

%ifdef ERR
dq 1.5x
; ERR: [[#@LINE-1]]:4: error: invalid floating-point constant `1.5x'
%else
section .data
dq 0x1p0, 0x1p+1, 0x1P-2, 0h1p3, $1p2, 0x1.8, 0x.8
%ifnum 0x1p0
db 1
%else
db 2
%endif
; CHECK:      0000 00000000 0000f03f 00000000 00000040
; CHECK-NEXT: 0010 00000000 0000d03f 00000000 00002040
; CHECK-NEXT: 0020 00000000 00001040 00000000 0000f83f
; CHECK-NEXT: 0030 00000000 0000e03f 02
%endif
