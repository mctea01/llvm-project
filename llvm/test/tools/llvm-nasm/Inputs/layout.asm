org 0x1000
section .text
  mov ax, data1
  mov bx, section.sec2.start
  mov cx, section.sec2.vstart
  call far2
section .data align=8
data1: dw 1,2,3
section sec2 start=0x1100 vstart=0x8000
far2: ret
  dd far2, data1
section sec3 follows=sec2 vfollows=.data valign=32
s3: db 1
  dw s3, far2
section .bss
bb: resd 4
section .text
  dw bb
