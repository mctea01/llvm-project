; RUN: llvm-mc --nasm -triple x86_64-pc-linux-gnu --show-encoding %s | FileCheck %s
; Encodings match NASM 2.16.01 except where noted.

bits 64
default rel
section .text
f:
  mov rax, [x]
  mov eax, [abs x]
  lea rcx, [x+8]
  mov [x], ecx
  mov byte [x], 1
  movzx eax, byte [rdi]
  movzx eax, word [rdi+rsi*2]
  movsx rax, dword [rdi]
  movsxd rax, dword [rdi]
  add rax, rbx
  add eax, 0x12345678
  add eax, 1
  sub rsp, 8
  and al, 0x0f
  or word [rax], 0x100
  xor r8d, r8d
  imul eax, ecx, 10
  imul rax, [rbx]
  shl rax, cl
  ror ebx, 3
  test byte [rax+1], 0x80
  cmp qword [rsp+16], 0
  sete al
  cmovne eax, edx
  lea rax, [rax+rax*2]
  lea rax, [rbx*8+0x10]
  lea rax, [rsp]
  lea rax, [r12]
  lea rax, [r13]
  lea rax, [rbp-8]
  lea rax, [rsi+rdi]
  lea rax, [rsp+rbx]
  lea rax, [rbx+rsp]
  push rbx
  pop r15
  push qword [rax]
  call rax
  call [rax+8]
  call qword [x]
  jmp rax
  jmp [rax]
  xchg eax, ebx
  bswap eax
  rep movsb
  rep stosq
  lock xadd [rdi], eax
  lock cmpxchg [rdi], ecx
  cpuid
  rdtsc
  syscall
  movd xmm0, eax
  movq xmm1, rax
  movq rax, xmm1
  movaps xmm0, [rsp+16]
  movups [rdi], xmm7
  pxor xmm8, xmm9
  pshufd xmm0, xmm1, 0x1b
  paddd xmm0, [x]
  aesenc xmm0, xmm1
  pclmulqdq xmm0, xmm1, 0x10
  vpaddd ymm0, ymm1, ymm2
  vmovdqa ymm0, [rax]
  vpxor xmm0, xmm0, xmm0
  vbroadcastss ymm0, [rax]
  vpermq ymm0, ymm1, 0x4e
  vpshufb ymm0, ymm1, [rdx+32]
  vzeroupper
  vfmadd231ps ymm0, ymm1, ymm2
  vpaddd zmm0, zmm1, zmm2
  vmovdqu32 zmm0, [rax]
  vpaddd zmm0{k1}, zmm1, zmm2
  vpaddd zmm0{k1}{z}, zmm1, zmm2
  vpaddd zmm0, zmm1, [rax]{1to16}
  vaddps zmm0, zmm1, zmm2, {rn-sae}
  kmovw k1, eax
  vpgatherdd ymm0, [rax+ymm1*4], ymm2
  fld dword [rax]
  fld qword [rax]
  fld tword [rax]
  fstp st1
  fxch st2
  fmul st0, st3
  fmulp st1
  faddp
  fild word [rax]
  fistp qword [rax]
  fnstsw ax
  movsb
  movsd
  movsd xmm0, xmm1
  cmpsd
  cmpsd xmm0, xmm1, 1
  cmpeqps xmm0, xmm1
  int3
  int 0x80
  ret 8
  ud2
  nop
  pause
  mov ax, ds
  mov ds, ax
  mov rax, cr0
  in al, dx
  out dx, eax
  xbegin f
  tzcnt eax, ecx
  popcnt rax, rbx
  crc32 eax, byte [rax]
  adcx rax, rbx
  mulx rax, rbx, rcx
  shlx eax, ebx, ecx
  sha256rnds2 xmm1, xmm2, xmm0
  endbr64
  mov r8b, [rax]
  mov sil, 1
  mov ah, 1
  mov rax, 0x123456789
  mov eax, -1
  mov rax, -1
  and rax, -16

  mov eax, [0x1000]
  mov eax, [fs:rel x]
  mov eax, [fs:x]
  a32 mov ecx, [abs 0x80000000]
  a32 mov ecx, [x]
  a32 lodsb
  a32 mov eax, [abs 0x1234]
  add ecx, strict dword 1
  add eax, strict dword 1
  imul eax, ebx, strict dword 2
  push strict dword 1
  push word 300
  push strict word 5
  mov rax, [$rax]
  mov rax, $rax
  mov rax, x
  mov r8, 1
  mov rax, 0xffffffff
  mov rbx, 0x80000000
section .data
x: dq 0
$rax: dq 0

; CHECK: movq x(%rip), %rax
; CHECK-SAME: encoding: [0x48,0x8b,0x05,A,A,A,A]
; CHECK: movl x, %eax
; CHECK-SAME: encoding: [0x8b,0x04,0x25,A,A,A,A]
; CHECK: leaq x+8(%rip), %rcx
; CHECK-SAME: encoding: [0x48,0x8d,0x0d,A,A,A,A]
; CHECK: movl %ecx, x(%rip)
; CHECK-SAME: encoding: [0x89,0x0d,A,A,A,A]
; CHECK: movb $1, x(%rip)
; CHECK-SAME: encoding: [0xc6,0x05,A,A,A,A,0x01]
; CHECK: movzbl (%rdi), %eax
; CHECK-SAME: encoding: [0x0f,0xb6,0x07]
; CHECK: movzwl (%rdi,%rsi,2), %eax
; CHECK-SAME: encoding: [0x0f,0xb7,0x04,0x77]
; CHECK: movslq (%rdi), %rax
; CHECK-SAME: encoding: [0x48,0x63,0x07]
; CHECK: movslq (%rdi), %rax
; CHECK-SAME: encoding: [0x48,0x63,0x07]
; CHECK: addq %rbx, %rax
; CHECK-SAME: encoding: [0x48,0x01,0xd8]
; CHECK: addl $305419896, %eax
; CHECK-SAME: encoding: [0x05,0x78,0x56,0x34,0x12]
; CHECK: addl $1, %eax
; CHECK-SAME: encoding: [0x83,0xc0,0x01]
; CHECK: subq $8, %rsp
; CHECK-SAME: encoding: [0x48,0x83,0xec,0x08]
; CHECK: andb $15, %al
; CHECK-SAME: encoding: [0x24,0x0f]
; CHECK: orw $256, (%rax)
; CHECK-SAME: encoding: [0x66,0x81,0x08,0x00,0x01]
; CHECK: xorl %r8d, %r8d
; CHECK-SAME: encoding: [0x45,0x31,0xc0]
; CHECK: imull $10, %ecx, %eax
; CHECK-SAME: encoding: [0x6b,0xc1,0x0a]
; CHECK: imulq (%rbx), %rax
; CHECK-SAME: encoding: [0x48,0x0f,0xaf,0x03]
; CHECK: shlq %cl, %rax
; CHECK-SAME: encoding: [0x48,0xd3,0xe0]
; CHECK: rorl $3, %ebx
; CHECK-SAME: encoding: [0xc1,0xcb,0x03]
; CHECK: testb $128, 1(%rax)
; CHECK-SAME: encoding: [0xf6,0x40,0x01,0x80]
; CHECK: cmpq $0, 16(%rsp)
; CHECK-SAME: encoding: [0x48,0x83,0x7c,0x24,0x10,0x00]
; CHECK: sete %al
; CHECK-SAME: encoding: [0x0f,0x94,0xc0]
; CHECK: cmovnel %edx, %eax
; CHECK-SAME: encoding: [0x0f,0x45,0xc2]
; CHECK: leaq (%rax,%rax,2), %rax
; CHECK-SAME: encoding: [0x48,0x8d,0x04,0x40]
; CHECK: leaq 16(,%rbx,8), %rax
; CHECK-SAME: encoding: [0x48,0x8d,0x04,0xdd,0x10,0x00,0x00,0x00]
; CHECK: leaq (%rsp), %rax
; CHECK-SAME: encoding: [0x48,0x8d,0x04,0x24]
; CHECK: leaq (%r12), %rax
; CHECK-SAME: encoding: [0x49,0x8d,0x04,0x24]
; CHECK: leaq (%r13), %rax
; CHECK-SAME: encoding: [0x49,0x8d,0x45,0x00]
; CHECK: leaq -8(%rbp), %rax
; CHECK-SAME: encoding: [0x48,0x8d,0x45,0xf8]
; CHECK: leaq (%rsi,%rdi), %rax
; CHECK-SAME: encoding: [0x48,0x8d,0x04,0x3e]
; CHECK: leaq (%rsp,%rbx), %rax
; CHECK-SAME: encoding: [0x48,0x8d,0x04,0x1c]
; CHECK: leaq (%rsp,%rbx), %rax
; CHECK-SAME: encoding: [0x48,0x8d,0x04,0x1c]
; CHECK: pushq %rbx
; CHECK-SAME: encoding: [0x53]
; CHECK: popq %r15
; CHECK-SAME: encoding: [0x41,0x5f]
; CHECK: pushq (%rax)
; CHECK-SAME: encoding: [0xff,0x30]
; CHECK: callq *%rax
; CHECK-SAME: encoding: [0xff,0xd0]
; CHECK: callq *8(%rax)
; CHECK-SAME: encoding: [0xff,0x50,0x08]
; CHECK: callq *x(%rip)
; CHECK-SAME: encoding: [0xff,0x15,A,A,A,A]
; CHECK: jmpq *%rax
; CHECK-SAME: encoding: [0xff,0xe0]
; CHECK: jmpq *(%rax)
; CHECK-SAME: encoding: [0xff,0x20]
; CHECK: xchgl %ebx, %eax
; CHECK-SAME: encoding: [0x93]
; CHECK: bswapl %eax
; CHECK-SAME: encoding: [0x0f,0xc8]
; CHECK: rep movsb (%rsi), %es:(%rdi)
; CHECK-SAME: encoding: [0xf3,0xa4]
; CHECK: rep stosq %rax, %es:(%rdi)
; CHECK-SAME: encoding: [0xf3,0x48,0xab]
; CHECK: lock xaddl %eax, (%rdi)
; CHECK-SAME: encoding: [0xf0,0x0f,0xc1,0x07]
; CHECK: lock cmpxchgl %ecx, (%rdi)
; CHECK-SAME: encoding: [0xf0,0x0f,0xb1,0x0f]
; CHECK: cpuid
; CHECK-SAME: encoding: [0x0f,0xa2]
; CHECK: rdtsc
; CHECK-SAME: encoding: [0x0f,0x31]
; CHECK: syscall
; CHECK-SAME: encoding: [0x0f,0x05]
; CHECK: movd %eax, %xmm0
; CHECK-SAME: encoding: [0x66,0x0f,0x6e,0xc0]
; CHECK: movq %rax, %xmm1
; CHECK-SAME: encoding: [0x66,0x48,0x0f,0x6e,0xc8]
; CHECK: movq %xmm1, %rax
; CHECK-SAME: encoding: [0x66,0x48,0x0f,0x7e,0xc8]
; CHECK: movaps 16(%rsp), %xmm0
; CHECK-SAME: encoding: [0x0f,0x28,0x44,0x24,0x10]
; CHECK: movups %xmm7, (%rdi)
; CHECK-SAME: encoding: [0x0f,0x11,0x3f]
; CHECK: pxor %xmm9, %xmm8
; CHECK-SAME: encoding: [0x66,0x45,0x0f,0xef,0xc1]
; CHECK: pshufd $27, %xmm1, %xmm0
; CHECK-SAME: encoding: [0x66,0x0f,0x70,0xc1,0x1b]
; CHECK: paddd x(%rip), %xmm0
; CHECK-SAME: encoding: [0x66,0x0f,0xfe,0x05,A,A,A,A]
; CHECK: aesenc %xmm1, %xmm0
; CHECK-SAME: encoding: [0x66,0x0f,0x38,0xdc,0xc1]
; CHECK: pclmulqdq $16, %xmm1, %xmm0
; CHECK-SAME: encoding: [0x66,0x0f,0x3a,0x44,0xc1,0x10]
; CHECK: vpaddd %ymm2, %ymm1, %ymm0
; CHECK-SAME: encoding: [0xc5,0xf5,0xfe,0xc2]
; CHECK: vmovdqa (%rax), %ymm0
; CHECK-SAME: encoding: [0xc5,0xfd,0x6f,0x00]
; CHECK: vpxor %xmm0, %xmm0, %xmm0
; CHECK-SAME: encoding: [0xc5,0xf9,0xef,0xc0]
; CHECK: vbroadcastss (%rax), %ymm0
; CHECK-SAME: encoding: [0xc4,0xe2,0x7d,0x18,0x00]
; CHECK: vpermq $78, %ymm1, %ymm0
; CHECK-SAME: encoding: [0xc4,0xe3,0xfd,0x00,0xc1,0x4e]
; CHECK: vpshufb 32(%rdx), %ymm1, %ymm0
; CHECK-SAME: encoding: [0xc4,0xe2,0x75,0x00,0x42,0x20]
; CHECK: vzeroupper
; CHECK-SAME: encoding: [0xc5,0xf8,0x77]
; CHECK: vfmadd231ps %ymm2, %ymm1, %ymm0
; CHECK-SAME: encoding: [0xc4,0xe2,0x75,0xb8,0xc2]
; CHECK: vpaddd %zmm2, %zmm1, %zmm0
; CHECK-SAME: encoding: [0x62,0xf1,0x75,0x48,0xfe,0xc2]
; CHECK: vmovdqu32 (%rax), %zmm0
; CHECK-SAME: encoding: [0x62,0xf1,0x7e,0x48,0x6f,0x00]
; CHECK: vpaddd %zmm2, %zmm1, %zmm0 {%k1}
; CHECK-SAME: encoding: [0x62,0xf1,0x75,0x49,0xfe,0xc2]
; CHECK: vpaddd %zmm2, %zmm1, %zmm0 {%k1} {z}
; CHECK-SAME: encoding: [0x62,0xf1,0x75,0xc9,0xfe,0xc2]
; CHECK: vpaddd (%rax){1to16}, %zmm1, %zmm0
; CHECK-SAME: encoding: [0x62,0xf1,0x75,0x58,0xfe,0x00]
; CHECK: vaddps {rn-sae}, %zmm2, %zmm1, %zmm0
; CHECK-SAME: encoding: [0x62,0xf1,0x74,0x18,0x58,0xc2]
; CHECK: kmovw %eax, %k1
; CHECK-SAME: encoding: [0xc5,0xf8,0x92,0xc8]
; CHECK: vpgatherdd %ymm2, (%rax,%ymm1,4), %ymm0
; CHECK-SAME: encoding: [0xc4,0xe2,0x6d,0x90,0x04,0x88]
; CHECK: flds (%rax)
; CHECK-SAME: encoding: [0xd9,0x00]
; CHECK: fldl (%rax)
; CHECK-SAME: encoding: [0xdd,0x00]
; CHECK: fldt (%rax)
; CHECK-SAME: encoding: [0xdb,0x28]
; CHECK: fstp %st(1)
; CHECK-SAME: encoding: [0xdd,0xd9]
; CHECK: fxch %st(2)
; CHECK-SAME: encoding: [0xd9,0xca]
; CHECK: fmul %st(3), %st
; CHECK-SAME: encoding: [0xd8,0xcb]
; CHECK: fmulp %st, %st(1)
; CHECK-SAME: encoding: [0xde,0xc9]
; CHECK: faddp %st, %st(1)
; CHECK-SAME: encoding: [0xde,0xc1]
; CHECK: filds (%rax)
; CHECK-SAME: encoding: [0xdf,0x00]
; CHECK: fistpll (%rax)
; CHECK-SAME: encoding: [0xdf,0x38]
; CHECK: fnstsw %ax
; CHECK-SAME: encoding: [0xdf,0xe0]
; CHECK: movsb (%rsi), %es:(%rdi)
; CHECK-SAME: encoding: [0xa4]
; CHECK: movsl (%rsi), %es:(%rdi)
; CHECK-SAME: encoding: [0xa5]
; CHECK: movsd %xmm1, %xmm0
; CHECK-SAME: encoding: [0xf2,0x0f,0x10,0xc1]
; CHECK: cmpsl %es:(%rdi), (%rsi)
; CHECK-SAME: encoding: [0xa7]
; CHECK: cmpltsd %xmm1, %xmm0
; CHECK-SAME: encoding: [0xf2,0x0f,0xc2,0xc1,0x01]
; CHECK: cmpeqps %xmm1, %xmm0
; CHECK-SAME: encoding: [0x0f,0xc2,0xc1,0x00]
; CHECK: int3
; CHECK-SAME: encoding: [0xcc]
; CHECK: int $128
; CHECK-SAME: encoding: [0xcd,0x80]
; CHECK: retq $8
; CHECK-SAME: encoding: [0xc2,0x08,0x00]
; CHECK: ud2
; CHECK-SAME: encoding: [0x0f,0x0b]
; CHECK: nop
; CHECK-SAME: encoding: [0x90]
; CHECK: pause
; CHECK-SAME: encoding: [0xf3,0x90]
; CHECK: movw %ds, %ax
; CHECK-SAME: encoding: [0x66,0x8c,0xd8]
; CHECK: movl %eax, %ds
; CHECK-SAME: encoding: [0x8e,0xd8]
; CHECK: movq %cr0, %rax
; CHECK-SAME: encoding: [0x0f,0x20,0xc0]
; CHECK: inb %dx, %al
; CHECK-SAME: encoding: [0xec]
; CHECK: outl %eax, %dx
; CHECK-SAME: encoding: [0xef]
; CHECK: xbegin f
; CHECK-SAME: encoding: [0xc7,0xf8,A,A,A,A]
; CHECK: tzcntl %ecx, %eax
; CHECK-SAME: encoding: [0xf3,0x0f,0xbc,0xc1]
; CHECK: popcntq %rbx, %rax
; CHECK-SAME: encoding: [0xf3,0x48,0x0f,0xb8,0xc3]
; CHECK: crc32b (%rax), %eax
; CHECK-SAME: encoding: [0xf2,0x0f,0x38,0xf0,0x00]
; CHECK: adcxq %rbx, %rax
; CHECK-SAME: encoding: [0x66,0x48,0x0f,0x38,0xf6,0xc3]
; CHECK: mulxq %rcx, %rbx, %rax
; CHECK-SAME: encoding: [0xc4,0xe2,0xe3,0xf6,0xc1]
; CHECK: shlxl %ecx, %ebx, %eax
; CHECK-SAME: encoding: [0xc4,0xe2,0x71,0xf7,0xc3]
; CHECK: sha256rnds2 %xmm0, %xmm2, %xmm1
; CHECK-SAME: encoding: [0x0f,0x38,0xcb,0xca]
; CHECK: endbr64
; CHECK-SAME: encoding: [0xf3,0x0f,0x1e,0xfa]
; CHECK: movb (%rax), %r8b
; CHECK-SAME: encoding: [0x44,0x8a,0x00]
; CHECK: movb $1, %sil
; CHECK-SAME: encoding: [0x40,0xb6,0x01]
; CHECK: movb $1, %ah
; CHECK-SAME: encoding: [0xb4,0x01]
; CHECK: movabsq $4886718345, %rax
; CHECK-SAME: encoding: [0x48,0xb8,0x89,0x67,0x45,0x23,0x01,0x00,0x00,0x00]
; CHECK: movl $-1, %eax
; CHECK-SAME: encoding: [0xb8,0xff,0xff,0xff,0xff]
; CHECK: movq $-1, %rax
; CHECK-SAME: encoding: [0x48,0xc7,0xc0,0xff,0xff,0xff,0xff]
; CHECK: andq $-16, %rax
; CHECK-SAME: encoding: [0x48,0x83,0xe0,0xf0]
; CHECK: movl 4096, %eax
; CHECK-SAME: encoding: [0x8b,0x04,0x25,0x00,0x10,0x00,0x00]
; CHECK: movl %fs:x(%rip), %eax
; CHECK-SAME: encoding: [0x64,0x8b,0x05,A,A,A,A]
; CHECK: movl %fs:x, %eax
; CHECK-SAME: encoding: [0x64,0x8b,0x04,0x25,A,A,A,A]
; CHECK: addr32 movl 2147483648, %ecx
; CHECK-SAME: encoding: [0x67,0x8b,0x0c,0x25,0x00,0x00,0x00,0x80]
; CHECK: movl x(%eip), %ecx
; CHECK-SAME: encoding: [0x67,0x8b,0x0d,A,A,A,A]
; CHECK: lodsb (%rsi), %al
; CHECK-SAME: encoding: [0xac]
; A moffs operand with a 32-bit address has no printed form in 64-bit mode
; that GNU as and llvm-mc read back the same way.
; CHECK: .byte 103 # a32 mov eax, [abs 0x1234]
; CHECK-NEXT: .byte 161
; CHECK-NEXT: .byte 52
; CHECK-NEXT: .byte 18
; CHECK-NEXT: .byte 0
; CHECK-NEXT: .byte 0
; CHECK: addl $1, %ecx
; CHECK-SAME: encoding: [0x81,0xc1,0x01,0x00,0x00,0x00]
; CHECK: addl $1, %eax
; CHECK-SAME: encoding: [0x05,0x01,0x00,0x00,0x00]
; CHECK: imull $2, %ebx, %eax
; CHECK-SAME: encoding: [0x69,0xc3,0x02,0x00,0x00,0x00]
; CHECK: pushq $1
; CHECK-SAME: encoding: [0x68,0x01,0x00,0x00,0x00]
; CHECK: pushw $300
; CHECK-SAME: encoding: [0x66,0x68,0x2c,0x01]
; CHECK: pushw $5
; CHECK-SAME: encoding: [0x66,0x68,0x05,0x00]
; CHECK: movq rax(%rip), %rax
; CHECK-SAME: encoding: [0x48,0x8b,0x05,A,A,A,A]
; CHECK: movabsq $rax, %rax
; CHECK-SAME: encoding: [0x48,0xb8,A,A,A,A,A,A,A,A]
; CHECK: movabsq $x, %rax
; CHECK-SAME: encoding: [0x48,0xb8,A,A,A,A,A,A,A,A]
; CHECK: movl $1, %r8d
; CHECK-SAME: encoding: [0x41,0xb8,0x01,0x00,0x00,0x00]
; CHECK: movl $4294967295, %eax
; CHECK-SAME: encoding: [0xb8,0xff,0xff,0xff,0xff]
; CHECK: movl $2147483648, %ebx
; CHECK-SAME: encoding: [0xbb,0x00,0x00,0x00,0x80]
