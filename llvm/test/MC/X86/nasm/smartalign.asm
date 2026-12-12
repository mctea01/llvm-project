; RUN: llvm-mc --nasm -triple i686-pc-linux-gnu -filetype=obj -o %t %s
; RUN: llvm-objdump -s %t | FileCheck %s
; The smartalign package: ALIGNMODE and its NOP sequences, the jump over
; long padding and the near jump. The bytes match NASM 3.02.
bits 32
%use smartalign
section .g32 exec
ALIGNMODE generic
%assign i 0
%rep 12
times i db 0xcc
align 16
int3
%assign i i+1
%endrep
section .p32 exec
ALIGNMODE p6
%assign i 0
%rep 20
times i db 0xcc
align 32
int3
%assign i i+3
%endrep
section .k7 exec
ALIGNMODE k7, nojmp
%assign i 0
%rep 6
times i db 0xcc
align 32
int3
%assign i i+5
%endrep
section .near exec
ALIGNMODE nop
nop
align 256
int3
bits 16
section .g16 exec
ALIGNMODE generic, 12
%assign i 0
%rep 10
times i db 0xcc
align 16
int3
%assign i i+1
%endrep
bits 64
section .p64 exec
ALIGNMODE p6
%assign i 0
%rep 8
times i db 0xcc
align 16
int3
%assign i i+2
%endrep
; A jump in front of the padding: the padding is computed after layout.
section .relax exec
relax: jmp .x
times 100 nop
.x: align 64
int3

; CHECK-LABEL: Contents of section .g32:
; CHECK-NEXT: 0000 cccceb0c 90909090 90909090 90909090
; CHECK-NEXT: 0010 cccccceb 0b909090 90909090 90909090
; CHECK-NEXT: 0020 cccccccc eb0a9090 90909090 90909090
; CHECK-NEXT: 0030 cccccccc cceb0990 90909090 90909090
; CHECK-NEXT: 0040 cccccccc cccceb08 90909090 90909090
; CHECK-NEXT: 0050 cccccccc cccccceb 07909090 90909090
; CHECK-NEXT: 0060 cccccccc cccccccc 8db42600 00000090
; CHECK-NEXT: 0070 cccccccc cccccccc cc8db426 00000000
; CHECK-NEXT: 0080 cccccccc cccccccc cccc8db6 00000000
; CHECK-NEXT: 0090 cccccccc cccccccc cccccc90 8d742600
; CHECK-NEXT: 00a0 cccccccc cccccccc cccccccc 8d742600
; CHECK-NEXT: 00b0 cc
; CHECK-LABEL: Contents of section .p32:
; CHECK-NEXT: 0000 cccccccc eb1a9090 90909090 90909090
; CHECK-NEXT: 0010 90909090 90909090 90909090 90909090
; CHECK-NEXT: 0020 cccccccc cccccceb 17909090 90909090
; CHECK-NEXT: 0030 90909090 90909090 90909090 90909090
; CHECK-NEXT: 0040 cccccccc cccccccc cccceb14 90909090
; CHECK-NEXT: 0050 90909090 90909090 90909090 90909090
; CHECK-NEXT: 0060 cccccccc cccccccc cccccccc cceb1190
; CHECK-NEXT: 0070 90909090 90909090 90909090 90909090
; CHECK-NEXT: 0080 cccccccc cccccccc cccccccc cccccccc
; CHECK-NEXT: 0090 0f1f8400 00000000 0f1f8400 00000000
; CHECK-NEXT: 00a0 cccccccc cccccccc cccccccc cccccccc
; CHECK-NEXT: 00b0 cccccc0f 1f840000 0000000f 1f440000
; CHECK-NEXT: 00c0 cccccccc cccccccc cccccccc cccccccc
; CHECK-NEXT: 00d0 cccccccc cccc0f1f 84000000 00006690
; CHECK-NEXT: 00e0 cccccccc cccccccc cccccccc cccccccc
; CHECK-NEXT: 00f0 cccccccc cccccccc cc0f1f80 00000000
; CHECK-NEXT: 0100 cccccccc cccccccc cccccccc cccccccc
; CHECK-NEXT: 0110 cccccccc cccccccc cccccccc 0f1f4000
; CHECK-NEXT: 0120 cccccccc cccccccc cccccccc cccccccc
; CHECK-NEXT: 0130 cccccccc cccccccc cccccccc cccccc90
; CHECK-NEXT: 0140 cccccccc cccccccc cccccccc cccccccc
; CHECK-NEXT: 0150 cccccccc cccccccc cccccccc cccccccc
; CHECK-NEXT: 0160 cccceb1c 90909090 90909090 90909090
; CHECK-NEXT: 0170 90909090 90909090 90909090 90909090
; CHECK-NEXT: 0180 cccccccc cccccccc cccccccc cccccccc
; CHECK-NEXT: 0190 cccccccc cccccccc cccccccc cccccccc
; CHECK-NEXT: 01a0 cccccccc cceb1990 90909090 90909090
; CHECK-NEXT: 01b0 90909090 90909090 90909090 90909090
; CHECK-NEXT: 01c0 cccccccc cccccccc cccccccc cccccccc
; CHECK-NEXT: 01d0 cccccccc cccccccc cccccccc cccccccc
; CHECK-NEXT: 01e0 cccccccc cccccccc eb169090 90909090
; CHECK-NEXT: 01f0 90909090 90909090 90909090 90909090
; CHECK-NEXT: 0200 cccccccc cccccccc cccccccc cccccccc
; CHECK-NEXT: 0210 cccccccc cccccccc cccccccc cccccccc
; CHECK-NEXT: 0220 cccccccc cccccccc cccccceb 13909090
; CHECK-NEXT: 0230 90909090 90909090 90909090 90909090
; CHECK-NEXT: 0240 cccccccc cccccccc cccccccc cccccccc
; CHECK-NEXT: 0250 cccccccc cccccccc cccccccc cccccccc
; CHECK-NEXT: 0260 cccccccc cccccccc cccccccc cccceb10
; CHECK-NEXT: 0270 90909090 90909090 90909090 90909090
; CHECK-NEXT: 0280 cccccccc cccccccc cccccccc cccccccc
; CHECK-NEXT: 0290 cccccccc cccccccc cccccccc cccccccc
; CHECK-NEXT: 02a0 cccccccc cccccccc cccccccc cccccccc
; CHECK-NEXT: 02b0 cc0f1f84 00000000 000f1f80 00000000
; CHECK-NEXT: 02c0 cccccccc cccccccc cccccccc cccccccc
; CHECK-NEXT: 02d0 cccccccc cccccccc cccccccc cccccccc
; CHECK-NEXT: 02e0 cccccccc cccccccc cccccccc cccccccc
; CHECK-NEXT: 02f0 cccccccc 0f1f8400 00000000 0f1f4000
; CHECK-NEXT: 0300 cccccccc cccccccc cccccccc cccccccc
; CHECK-NEXT: 0310 cccccccc cccccccc cccccccc cccccccc
; CHECK-NEXT: 0320 cccccccc cccccccc cccccccc cccccccc
; CHECK-NEXT: 0330 cccccccc cccccc0f 1f840000 00000090
; CHECK-NEXT: 0340 cccccccc cccccccc cccccccc cccccccc
; CHECK-NEXT: 0350 cccccccc cccccccc cccccccc cccccccc
; CHECK-NEXT: 0360 cccccccc cccccccc cccccccc cccccccc
; CHECK-NEXT: 0370 cccccccc cccccccc cccc660f 1f440000
; CHECK-NEXT: 0380 cc
; CHECK-LABEL: Contents of section .k7:
; CHECK-NEXT: 0000 cccccccc cccc8d04 05000000 008d0405
; CHECK-NEXT: 0010 00000000 8d040500 0000008d 44200090
; CHECK-NEXT: 0020 cccccccc cccccccc cccccc8d 04050000
; CHECK-NEXT: 0030 00008d04 05000000 008d0405 00000000
; CHECK-NEXT: 0040 cccccccc cccccccc cccccccc cccccccc
; CHECK-NEXT: 0050 8d040500 0000008d 04050000 00008bc0
; CHECK-NEXT: 0060 cccccccc cccccccc cccccccc cccccccc
; CHECK-NEXT: 0070 cccccccc cc8d0405 00000000 8d442000
; CHECK-NEXT: 0080 cccccccc cccccccc cccccccc cccccccc
; CHECK-NEXT: 0090 cccccccc cccccccc cccc8d80 00000000
; CHECK-NEXT: 00a0 cc
; CHECK-LABEL: Contents of section .near:
; CHECK-NEXT: 0000 90e9fa00 00009090 90909090 90909090
; CHECK-NEXT: 0010 90909090 90909090 90909090 90909090
; CHECK-NEXT: 0020 90909090 90909090 90909090 90909090
; CHECK-NEXT: 0030 90909090 90909090 90909090 90909090
; CHECK-NEXT: 0040 90909090 90909090 90909090 90909090
; CHECK-NEXT: 0050 90909090 90909090 90909090 90909090
; CHECK-NEXT: 0060 90909090 90909090 90909090 90909090
; CHECK-NEXT: 0070 90909090 90909090 90909090 90909090
; CHECK-NEXT: 0080 90909090 90909090 90909090 90909090
; CHECK-NEXT: 0090 90909090 90909090 90909090 90909090
; CHECK-NEXT: 00a0 90909090 90909090 90909090 90909090
; CHECK-NEXT: 00b0 90909090 90909090 90909090 90909090
; CHECK-NEXT: 00c0 90909090 90909090 90909090 90909090
; CHECK-NEXT: 00d0 90909090 90909090 90909090 90909090
; CHECK-NEXT: 00e0 90909090 90909090 90909090 90909090
; CHECK-NEXT: 00f0 90909090 90909090 90909090 90909090
; CHECK-NEXT: 0100 cc
; CHECK-LABEL: Contents of section .g16:
; CHECK-NEXT: 0000 cccceb0c 90909090 90909090 90909090
; CHECK-NEXT: 0010 cccccceb 0b909090 90909090 90909090
; CHECK-NEXT: 0020 cccccccc 8db40000 8dbd0000 8db40000
; CHECK-NEXT: 0030 cccccccc cc8db400 008dbd00 008d7400
; CHECK-NEXT: 0040 cccccccc cccc8db4 00008dbd 000089f6
; CHECK-NEXT: 0050 cccccccc cccccc8d b400008d bd000090
; CHECK-NEXT: 0060 cccccccc cccccccc 8db40000 8dbd0000
; CHECK-NEXT: 0070 cccccccc cccccccc cc8db400 008d7d00
; CHECK-NEXT: 0080 cccccccc cccccccc cccc8db4 000089ff
; CHECK-NEXT: 0090 cc
; CHECK-LABEL: Contents of section .p64:
; CHECK-NEXT: 0000 cccccc0f 1f840000 0000000f 1f440000
; CHECK-NEXT: 0010 cccccccc cc0f1f84 00000000 000f1f00
; CHECK-NEXT: 0020 cccccccc cccccc0f 1f840000 00000090
; CHECK-NEXT: 0030 cccccccc cccccccc cc0f1f80 00000000
; CHECK-NEXT: 0040 cccccccc cccccccc cccccc0f 1f440000
; CHECK-NEXT: 0050 cccccccc cccccccc cccccccc cc0f1f00
; CHECK-NEXT: 0060 cccccccc cccccccc cccccccc cccccc90
; CHECK-NEXT: 0070 cc
; CHECK-LABEL: Contents of section .relax:
; CHECK-NEXT: 0000 eb649090 90909090 90909090 90909090
; CHECK-NEXT: 0010 90909090 90909090 90909090 90909090
; CHECK-NEXT: 0020 90909090 90909090 90909090 90909090
; CHECK-NEXT: 0030 90909090 90909090 90909090 90909090
; CHECK-NEXT: 0040 90909090 90909090 90909090 90909090
; CHECK-NEXT: 0050 90909090 90909090 90909090 90909090
; CHECK-NEXT: 0060 90909090 9090eb18 90909090 90909090
; CHECK-NEXT: 0070 90909090 90909090 90909090 90909090
; CHECK-NEXT: 0080 cc
