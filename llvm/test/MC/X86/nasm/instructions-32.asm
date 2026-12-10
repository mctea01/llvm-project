; RUN: llvm-mc --nasm -triple i686-pc-linux-gnu --show-encoding %s | FileCheck %s
; Encodings match NASM 2.16.01 except where noted.

bits 32
section .text
g:
  mov eax, [esp+4]
  mov ecx, [ebp-8]
  lea eax, [eax+ebx*4+100]
  mov eax, [eax*2]
  mov eax, [nosplit eax*2]
  mov eax, [ebx*3]
  mov eax, [eax+eax]
  mov eax, [esi+edi]
  mov eax, [eax*4]
  mov eax, [x]
  mov eax, x
  push x
  push dword 5
  push word 5
  push 300
  push ebx
  pushad
  popad
  pushfd
  o16 push 1
  a16 mov eax, [bx+si]
  ; NASM emits the prefixes as 66 67; the encoder orders them 67 66.
  mov ax, [bx]
  call g
  call near g
  jmp short g
  jmp g
  jcxz g
  jecxz g
  loop g
  mov ax, 5
  mov word [eax], 1
  inc eax
  dec ecx
  mov eax, [fs:0]
  mov eax, [gs:eax+4]
  mov eax, [es:edi]
  fld st0
  fadd st0, st2
  fsub to st3
  fdiv st1
  fstp tword [eax]
  movq mm0, [eax]
  paddb mm0, mm1
  emms
  ret
  retn
  retf
  leave
  enter 16, 0
  in al, 0x60
  out 0x60, al
  cmpxchg8b [eax]
  arpl [eax], dx
  aaa
  daa
  bound eax, [ebx]
  into
  a16 mov eax, [0x1234]
section .data
x: dd g, x, $
  dw 1

; CHECK: movl 4(%esp), %eax
; CHECK-SAME: encoding: [0x8b,0x44,0x24,0x04]
; CHECK: movl -8(%ebp), %ecx
; CHECK-SAME: encoding: [0x8b,0x4d,0xf8]
; CHECK: leal 100(%eax,%ebx,4), %eax
; CHECK-SAME: encoding: [0x8d,0x44,0x98,0x64]
; CHECK: movl (%eax,%eax), %eax
; CHECK-SAME: encoding: [0x8b,0x04,0x00]
; CHECK: movl (,%eax,2), %eax
; CHECK-SAME: encoding: [0x8b,0x04,0x45,0x00,0x00,0x00,0x00]
; CHECK: movl (%ebx,%ebx,2), %eax
; CHECK-SAME: encoding: [0x8b,0x04,0x5b]
; CHECK: movl (%eax,%eax), %eax
; CHECK-SAME: encoding: [0x8b,0x04,0x00]
; CHECK: movl (%esi,%edi), %eax
; CHECK-SAME: encoding: [0x8b,0x04,0x3e]
; CHECK: movl (,%eax,4), %eax
; CHECK-SAME: encoding: [0x8b,0x04,0x85,0x00,0x00,0x00,0x00]
; CHECK: movl x, %eax
; CHECK-SAME: encoding: [0xa1,A,A,A,A]
; CHECK: movl $x, %eax
; CHECK-SAME: encoding: [0xb8,A,A,A,A]
; CHECK: pushl $x
; CHECK-SAME: encoding: [0x6a,A]
; CHECK: pushl $5
; CHECK-SAME: encoding: [0x6a,0x05]
; CHECK: pushw $5
; CHECK-SAME: encoding: [0x66,0x6a,0x05]
; CHECK: pushl $300
; CHECK-SAME: encoding: [0x68,0x2c,0x01,0x00,0x00]
; CHECK: pushl %ebx
; CHECK-SAME: encoding: [0x53]
; CHECK: pushal
; CHECK-SAME: encoding: [0x60]
; CHECK: popal
; CHECK-SAME: encoding: [0x61]
; CHECK: pushfl
; CHECK-SAME: encoding: [0x9c]
; CHECK: pushl $1
; CHECK-SAME: encoding: [0x6a,0x01]
; CHECK: movl (%bx,%si), %eax
; CHECK-SAME: encoding: [0x67,0x8b,0x00]
; CHECK: movw (%bx), %ax
; CHECK-SAME: encoding: [0x67,0x66,0x8b,0x07]
; CHECK: calll g
; CHECK-SAME: encoding: [0xe8,A,A,A,A]
; CHECK: {disp32} calll g
; CHECK-SAME: encoding: [0xe8,A,A,A,A]
; CHECK: jmp g
; CHECK-SAME: encoding: [0xeb,A]
; CHECK: jmp g
; CHECK-SAME: encoding: [0xeb,A]
; CHECK: jcxz g
; CHECK-SAME: encoding: [0x67,0xe3,A]
; CHECK: jecxz g
; CHECK-SAME: encoding: [0xe3,A]
; CHECK: loop g
; CHECK-SAME: encoding: [0xe2,A]
; CHECK: movw $5, %ax
; CHECK-SAME: encoding: [0x66,0xb8,0x05,0x00]
; CHECK: movw $1, (%eax)
; CHECK-SAME: encoding: [0x66,0xc7,0x00,0x01,0x00]
; CHECK: incl %eax
; CHECK-SAME: encoding: [0x40]
; CHECK: decl %ecx
; CHECK-SAME: encoding: [0x49]
; CHECK: movl %fs:0, %eax
; CHECK-SAME: encoding: [0x64,0xa1,0x00,0x00,0x00,0x00]
; CHECK: movl %gs:4(%eax), %eax
; CHECK-SAME: encoding: [0x65,0x8b,0x40,0x04]
; CHECK: movl %es:(%edi), %eax
; CHECK-SAME: encoding: [0x26,0x8b,0x07]
; CHECK: fld %st(0)
; CHECK-SAME: encoding: [0xd9,0xc0]
; CHECK: fadd %st(2), %st
; CHECK-SAME: encoding: [0xd8,0xc2]
; CHECK: fsubr %st, %st(3)
; CHECK-SAME: encoding: [0xdc,0xeb]
; CHECK: fdiv %st(1), %st
; CHECK-SAME: encoding: [0xd8,0xf1]
; CHECK: fstpt (%eax)
; CHECK-SAME: encoding: [0xdb,0x38]
; CHECK: movq (%eax), %mm0
; CHECK-SAME: encoding: [0x0f,0x6f,0x00]
; CHECK: paddb %mm1, %mm0
; CHECK-SAME: encoding: [0x0f,0xfc,0xc1]
; CHECK: emms
; CHECK-SAME: encoding: [0x0f,0x77]
; CHECK: retl
; CHECK-SAME: encoding: [0xc3]
; CHECK: retl
; CHECK-SAME: encoding: [0xc3]
; CHECK: lretl
; CHECK-SAME: encoding: [0xcb]
; CHECK: leave
; CHECK-SAME: encoding: [0xc9]
; CHECK: enter $16, $0
; CHECK-SAME: encoding: [0xc8,0x10,0x00,0x00]
; CHECK: inb $96, %al
; CHECK-SAME: encoding: [0xe4,0x60]
; CHECK: outb %al, $96
; CHECK-SAME: encoding: [0xe6,0x60]
; CHECK: cmpxchg8b (%eax)
; CHECK-SAME: encoding: [0x0f,0xc7,0x08]
; CHECK: arpl %dx, (%eax)
; CHECK-SAME: encoding: [0x63,0x10]
; CHECK: aaa
; CHECK-SAME: encoding: [0x37]
; CHECK: daa
; CHECK-SAME: encoding: [0x27]
; CHECK: bound %eax, (%ebx)
; CHECK-SAME: encoding: [0x62,0x03]
; CHECK: into
; CHECK-SAME: encoding: [0xce]
; CHECK: movl 4660, %eax
; CHECK-SAME: encoding: [0x67,0xa1,0x34,0x12]
