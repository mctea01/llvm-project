; RUN: llvm-mc --nasm -triple x86_64-pc-linux-gnu -filetype=obj -o %t %s
; RUN: llvm-objdump -s -j .data -j .text %t | FileCheck %s
; Section contents match NASM 2.16.01.

; expressions, data, times, struc
%define N 4
%assign M N*2
SIZE equ 10h
section .data
a: db 1, 2, 'ab', "cd", `e\n`, 0
   dw 0x1234, 1234h, $1234, 0q17, 17o, 101b, 0b101, 0y11, 1_000
   dd 1.5, -2.25e1, 3.0
   dq 1.0e10, -1
   dt 1.5
   do 1.0
   dw 'ab'
   dd 'abcd'
   dd SIZE*2+1, (M << 2) | 1, ~0, -SIZE, 7/2, -7//2, 7 % 3, -7 %% 3
   dd 1 ? 2 : 3
   db '', 0xff
   dw '', 1
   db 2 dup ('abcd')
   db 2 dup ('ab', 1)
   dd (3 > 2) + (2 == 2) + (1 != 1)
   times N db 0xcc
   times 2 dw 1, 2
b: dd b - a
   dd $ - a
   dd $$ - a
   times 2 dd $ - a
   times 2 db 0x90, $ - b
   align 8
   db 1
   align 16, db 0
   db 2
struc point
  .x: resd 1
  .y: resd 1
  .name: resb 8
endstruc
   dd point_size, point.x, point.y, point.name
p1: istruc point
  at point.x, dd 3
  at point.y, dd 4
  at point.name, db 'hi'
iend
   dd $ - p1
[section .data]
   db 0x5a
section .bss
buf: resb 16
     resw 2
     resd 1
     resq 1
     alignb 32
big: resb 64
section .text
start:
  mov eax, SIZE
  mov ebx, M
.loop:
  dec eax
  jnz .loop
  times 3 nop
  ret

; CHECK: Contents of section .text:
; CHECK-NEXT:  0000 b8100000 00bb0800 0000ffc8 75fc9090  ............u...
; CHECK-NEXT:  0010 90c3                                 ..
; CHECK: Contents of section .data:
; CHECK-NEXT:  0000 01026162 6364650a 00341234 1234120f  ..abcde..4.4.4..
; CHECK-NEXT:  0010 000f0005 00050003 00e80300 00c03f00  ..............?.
; CHECK-NEXT:  0020 00b4c100 00404000 0000205f a00242ff  .....@@... _..B.
; CHECK-NEXT:  0030 ffffffff ffffff00 00000000 0000c0ff  ................
; CHECK-NEXT:  0040 3f000000 00000000 00000000 000000ff  ?...............
; CHECK-NEXT:  0050 3f616261 62636421 00000021 000000ff  ?ababcd!...!....
; CHECK-NEXT:  0060 fffffff0 ffffff03 000000fd ffffff01  ................
; CHECK-NEXT:  0070 000000ff ffffff02 000000ff 01006162  ..............ab
; CHECK-NEXT:  0080 63646162 63646162 01616201 02000000  cdabcdab.ab.....
; CHECK-NEXT:  0090 cccccccc 01000200 01000200 9c000000  ................
; CHECK-NEXT:  00a0 a0000000 00000000 a8000000 a8000000  ................
; CHECK-NEXT:  00b0 90149014 90909090 01000000 00000000  ................
; CHECK-NEXT:  00c0 02100000 00000000 00040000 00080000  ................
; CHECK-NEXT:  00d0 00030000 00040000 00686900 00000000  .........hi.....
; CHECK-NEXT:  00e0 00100000 005a                        .....Z
