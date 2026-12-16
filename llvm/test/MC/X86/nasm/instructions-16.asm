; RUN: llvm-mc --nasm -triple i686-pc-linux-gnu --show-encoding %s | FileCheck %s
; Encodings match NASM 2.16.01 except where noted.

bits 16
section .text
h:
  mov ax, [bx+si]
  mov ax, [si+bx]
  mov ax, [bp+di+4]
  mov ax, [bp]
  mov ax, [di]
  mov ax, [1234h]
  ; NASM emits the prefixes as 66 67; the encoder orders them 67 66.
  mov eax, [ebx]
  push 5
  push dword 5
  push ax
  push eax
  mov ax, h
  call h
  jmp h
  ; NASM emits f3 67 a4.
  a32 rep movsb
  o32 lodsw
  int 10h
  retf
  mov ds, ax
  mov ax, es
  lgdt [bx]
  jmp short h
  a32 mov ax, [0x1234]
  a16 mov ax, [0x1234]

; CHECK: movw (%bx,%si), %ax
; CHECK-SAME: encoding: [0x8b,0x00]
; CHECK: movw (%bx,%si), %ax
; CHECK-SAME: encoding: [0x8b,0x00]
; CHECK: movw 4(%bp,%di), %ax
; CHECK-SAME: encoding: [0x8b,0x43,0x04]
; CHECK: movw (%bp), %ax
; CHECK-SAME: encoding: [0x8b,0x46,0x00]
; CHECK: movw (%di), %ax
; CHECK-SAME: encoding: [0x8b,0x05]
; CHECK: movw 4660, %ax
; CHECK-SAME: encoding: [0xa1,0x34,0x12]
; CHECK: movl (%ebx), %eax
; CHECK-SAME: encoding: [0x67,0x66,0x8b,0x03]
; CHECK: pushw $5
; CHECK-SAME: encoding: [0x6a,0x05]
; CHECK: pushl $5
; CHECK-SAME: encoding: [0x66,0x6a,0x05]
; CHECK: pushw %ax
; CHECK-SAME: encoding: [0x50]
; CHECK: pushl %eax
; CHECK-SAME: encoding: [0x66,0x50]
; CHECK: movw $h, %ax
; CHECK-SAME: encoding: [0xb8,A,A]
; CHECK: callw h
; CHECK-SAME: encoding: [0xe8,A,A]
; CHECK: jmp h
; CHECK-SAME: encoding: [0xeb,A]
; CHECK: rep movsb (%si), %es:(%di)
; CHECK-SAME: encoding: [0xf3,0xa4]
; CHECK: lodsw (%si), %ax
; CHECK-SAME: encoding: [0xad]
; CHECK: int $16
; CHECK-SAME: encoding: [0xcd,0x10]
; CHECK: lretw
; CHECK-SAME: encoding: [0xcb]
; CHECK: movw %ax, %ds
; CHECK-SAME: encoding: [0x8e,0xd8]
; CHECK: movw %es, %ax
; CHECK-SAME: encoding: [0x8c,0xc0]
; CHECK: lgdtw (%bx)
; CHECK-SAME: encoding: [0x0f,0x01,0x17]
; CHECK: jmp h
; CHECK-SAME: encoding: [0xeb,A]
; A moffs operand with a 32-bit address has no printed form in 16-bit mode
; (GNU as and llvm-mc read it back as the 16-bit one).
; CHECK: .byte 103 # a32 mov ax, [0x1234]
; CHECK-NEXT: .byte 161
; CHECK-NEXT: .byte 52
; CHECK-NEXT: .byte 18
; CHECK-NEXT: .byte 0
; CHECK-NEXT: .byte 0
; CHECK: movw 4660, %ax
; CHECK-SAME: encoding: [0xa1,0x34,0x12]
