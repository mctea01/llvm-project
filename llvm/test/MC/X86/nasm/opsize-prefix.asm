; RUN: llvm-mc --nasm -triple x86_64-pc-linux-gnu -filetype=obj -o %t %s
; RUN: llvm-objdump -d -j .t16 --triple=i386-pc-linux-code16 %t | FileCheck --check-prefix=B16 %s
; RUN: llvm-objdump -d -j .t32 --triple=i386-pc-linux-gnu %t | FileCheck --check-prefix=B32 %s
; RUN: llvm-objdump -d -j .t64 %t | FileCheck --check-prefix=B64 %s
; O16, O32 and O64 set the operand size: the operand-size prefix and REX.W
; are added or removed to match, as in NASM 3.02. Prefixes are written in
; NASM 3.02's order: segment, A16/A32, LOCK, operand size, REP/REPNE.
; Mnemonics without a size (IRET, PUSHF, PUSH FS) take the mode's size.

section .t16 progbits exec
bits 16
  iret
  iretw
  iretd
  o32 iret
  pushf
  pushfw
  pushfd
  o32 pushf
  retw
  retd
  retfd
  retw 4
  retfd 4
  leavew
  leaved
  enterw 1,2
  enterd 1,2
  o32 movsd
  o16 movsw
  o32 call t16
  rep fs movsw
  a32 rep movsw
t16:
; B16: {{^ *[0-9a-f]+}}: cf{{[[:space:]]}}
; B16-NEXT: {{^ *[0-9a-f]+}}: cf{{[[:space:]]}}
; B16-NEXT: {{^ *[0-9a-f]+}}: 66 cf{{[[:space:]]}}
; B16-NEXT: {{^ *[0-9a-f]+}}: 66 cf{{[[:space:]]}}
; B16-NEXT: {{^ *[0-9a-f]+}}: 9c{{[[:space:]]}}
; B16-NEXT: {{^ *[0-9a-f]+}}: 9c{{[[:space:]]}}
; B16-NEXT: {{^ *[0-9a-f]+}}: 66 9c{{[[:space:]]}}
; B16-NEXT: {{^ *[0-9a-f]+}}: 66 9c{{[[:space:]]}}
; B16-NEXT: {{^ *[0-9a-f]+}}: c3{{[[:space:]]}}
; B16-NEXT: {{^ *[0-9a-f]+}}: 66 c3{{[[:space:]]}}
; B16-NEXT: {{^ *[0-9a-f]+}}: 66 cb{{[[:space:]]}}
; B16-NEXT: {{^ *[0-9a-f]+}}: c2 04 00{{[[:space:]]}}
; B16-NEXT: {{^ *[0-9a-f]+}}: 66 ca 04 00{{[[:space:]]}}
; B16-NEXT: {{^ *[0-9a-f]+}}: c9{{[[:space:]]}}
; B16-NEXT: {{^ *[0-9a-f]+}}: 66 c9{{[[:space:]]}}
; B16-NEXT: {{^ *[0-9a-f]+}}: c8 01 00 02{{[[:space:]]}}
; B16-NEXT: {{^ *[0-9a-f]+}}: 66 c8 01 00 02{{[[:space:]]}}
; B16-NEXT: {{^ *[0-9a-f]+}}: 66 a5{{[[:space:]]}}
; B16-NEXT: {{^ *[0-9a-f]+}}: a5{{[[:space:]]}}
; B16-NEXT: {{^ *[0-9a-f]+}}: 66 e8 06 00 00 00{{[[:space:]]}}
; B16-NEXT: {{^ *[0-9a-f]+}}: 64 f3 a5{{[[:space:]]}}
; B16-NEXT: {{^ *[0-9a-f]+}}: 67 f3 a5{{[[:space:]]}}

section .t32 progbits exec
bits 32
  iret
  iretw
  o16 iret
  o32 iret
  pushf
  popf
  pushfw
  popfw
  o16 pushf
  o32 pushfw
  retw
  retd
  retfw
  retfd
  retw 4
  leavew
  leaved
  enterw 1,2
  push fs
  pop fs
  push gs
  push ds
  push cs
  push word fs
  o16 push fs
  o16 movsd
  o16 movsw
  o32 cbw
  o16 cwde
  o32 cwd
  o16 call t32
  o16 rep movsd
  rep o16 movsd
  a16 o16 rep movsd
  o16 a16 movsd
  lock o16 add dword [eax], 1
  o16 add dword [fs:eax], 1
  o16 add dword [fs:bx], 1
  lock add word [fs:bx], 1
  fs lock add word [bx], 1
  rep fs movsw
  fs rep movsw
  a16 rep fs movsw
  rep movsw
  lock add word [eax], 1
  o16 xacquire lock add dword [eax], 1
  rep a16 movsw
  o16 paddd xmm0, xmm1
  o16 movd xmm0, eax
  o16 vaddps ymm0, ymm1, ymm2
t32:
; B32: {{^ *[0-9a-f]+}}: cf{{[[:space:]]}}
; B32-NEXT: {{^ *[0-9a-f]+}}: 66 cf{{[[:space:]]}}
; B32-NEXT: {{^ *[0-9a-f]+}}: 66 cf{{[[:space:]]}}
; B32-NEXT: {{^ *[0-9a-f]+}}: cf{{[[:space:]]}}
; B32-NEXT: {{^ *[0-9a-f]+}}: 9c{{[[:space:]]}}
; B32-NEXT: {{^ *[0-9a-f]+}}: 9d{{[[:space:]]}}
; B32-NEXT: {{^ *[0-9a-f]+}}: 66 9c{{[[:space:]]}}
; B32-NEXT: {{^ *[0-9a-f]+}}: 66 9d{{[[:space:]]}}
; B32-NEXT: {{^ *[0-9a-f]+}}: 66 9c{{[[:space:]]}}
; B32-NEXT: {{^ *[0-9a-f]+}}: 9c{{[[:space:]]}}
; B32-NEXT: {{^ *[0-9a-f]+}}: 66 c3{{[[:space:]]}}
; B32-NEXT: {{^ *[0-9a-f]+}}: c3{{[[:space:]]}}
; B32-NEXT: {{^ *[0-9a-f]+}}: 66 cb{{[[:space:]]}}
; B32-NEXT: {{^ *[0-9a-f]+}}: cb{{[[:space:]]}}
; B32-NEXT: {{^ *[0-9a-f]+}}: 66 c2 04 00{{[[:space:]]}}
; B32-NEXT: {{^ *[0-9a-f]+}}: 66 c9{{[[:space:]]}}
; B32-NEXT: {{^ *[0-9a-f]+}}: c9{{[[:space:]]}}
; B32-NEXT: {{^ *[0-9a-f]+}}: 66 c8 01 00 02{{[[:space:]]}}
; B32-NEXT: {{^ *[0-9a-f]+}}: 0f a0{{[[:space:]]}}
; B32-NEXT: {{^ *[0-9a-f]+}}: 0f a1{{[[:space:]]}}
; B32-NEXT: {{^ *[0-9a-f]+}}: 0f a8{{[[:space:]]}}
; B32-NEXT: {{^ *[0-9a-f]+}}: 1e{{[[:space:]]}}
; B32-NEXT: {{^ *[0-9a-f]+}}: 0e{{[[:space:]]}}
; B32-NEXT: {{^ *[0-9a-f]+}}: 0f a0{{[[:space:]]}}
; B32-NEXT: {{^ *[0-9a-f]+}}: 66 0f a0{{[[:space:]]}}
; B32-NEXT: {{^ *[0-9a-f]+}}: 66 a5{{[[:space:]]}}
; B32-NEXT: {{^ *[0-9a-f]+}}: 66 a5{{[[:space:]]}}
; B32-NEXT: {{^ *[0-9a-f]+}}: 98{{[[:space:]]}}
; B32-NEXT: {{^ *[0-9a-f]+}}: 66 98{{[[:space:]]}}
; B32-NEXT: {{^ *[0-9a-f]+}}: 99{{[[:space:]]}}
; B32-NEXT: {{^ *[0-9a-f]+}}: 66 e8 56 00{{[[:space:]]}}
; B32-NEXT: {{^ *[0-9a-f]+}}: 66 f3 a5{{[[:space:]]}}
; B32-NEXT: {{^ *[0-9a-f]+}}: 66 f3 a5{{[[:space:]]}}
; B32-NEXT: {{^ *[0-9a-f]+}}: 67 66 f3 a5{{[[:space:]]}}
; B32-NEXT: {{^ *[0-9a-f]+}}: 67 66 a5{{[[:space:]]}}
; B32-NEXT: {{^ *[0-9a-f]+}}: f0{{[[:space:]]}}
; B32-NEXT: {{^ *[0-9a-f]+}}: 66 83 00 01{{[[:space:]]}}
; B32-NEXT: {{^ *[0-9a-f]+}}: 64 66 83 00 01{{[[:space:]]}}
; B32-NEXT: {{^ *[0-9a-f]+}}: 64 67 66 83 07 01{{[[:space:]]}}
; B32-NEXT: {{^ *[0-9a-f]+}}: 64 67 f0 66 83 07 01{{[[:space:]]}}
; B32-NEXT: {{^ *[0-9a-f]+}}: 64 67 f0 66 83 07 01{{[[:space:]]}}
; B32-NEXT: {{^ *[0-9a-f]+}}: 64 66 f3 a5{{[[:space:]]}}
; B32-NEXT: {{^ *[0-9a-f]+}}: 64 66 f3 a5{{[[:space:]]}}
; B32-NEXT: {{^ *[0-9a-f]+}}: 64 67 66 f3 a5{{[[:space:]]}}
; B32-NEXT: {{^ *[0-9a-f]+}}: 66 f3 a5{{[[:space:]]}}
; B32-NEXT: {{^ *[0-9a-f]+}}: f0{{[[:space:]]}}
; B32-NEXT: {{^ *[0-9a-f]+}}: 66 83 00 01{{[[:space:]]}}
; B32-NEXT: {{^ *[0-9a-f]+}}: f0{{[[:space:]]}}
; B32-NEXT: {{^ *[0-9a-f]+}}: 66 f2 83 00 01{{[[:space:]]}}
; B32-NEXT: {{^ *[0-9a-f]+}}: 67 66 f3 a5{{[[:space:]]}}
; B32-NEXT: {{^ *[0-9a-f]+}}: 66 0f fe c1{{[[:space:]]}}
; B32-NEXT: {{^ *[0-9a-f]+}}: 66 0f 6e c0{{[[:space:]]}}
; B32-NEXT: {{^ *[0-9a-f]+}}: c5 f4 58 c2{{[[:space:]]}}

section .t64 progbits exec
bits 64
  iret
  iretw
  iretd
  iretq
  o64 iret
  o32 iret
  o16 iret
  pushf
  pushfw
  push fs
  pop fs
  push gs
  retw
  retq
  retfw
  retfd
  retw 4
  retfd 4
  leavew
  leaveq
  enterw 1,2
  o64 push rax
  o64 push r8
  o64 pop rax
  o64 push 1
  o64 push qword [rax]
  o64 jmp rax
  o64 call [rax]
  o64 ret
  o64 ret 4
  o64 retf
  o64 leave
  o64 enter 1,2
  o64 pushf
  o64 popf
  o64 lgdt [rax]
  o64 sidt [rax]
  o64 loop t64
  o64 jrcxz t64
  o64 jz t64
  o64 jmp t64
  o64 call t64
  o64 push fs
  o64 pop gs
  o64 cbw
  o64 cwd
  o64 lodsw
  o64 mov ax, ds
  o64 mov cr0, rax
  o32 movsq
  o16 cdqe
  o32 cqo
  o16 movsq
  o16 add rax, 1
  o32 add rax, 1
  o32 add r8, 1
  o32 movsx rax, bl
  o32 cmpxchg16b [rax]
  o32 mov spl, al
  o16 movsxd rax, ebx
  o16 rep movsq
  o16 lock add qword [fs:eax], 1
  o16 push rax
  o16 jmp rax
  o32 push rax
  o32 ret
  o32 retf
  o16 leave
  o16 lgdt [rax]
t64:
; B64: {{^ *[0-9a-f]+}}: cf{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 66 cf{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: cf{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 48 cf{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 48 cf{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: cf{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 66 cf{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 9c{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 66 9c{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 0f a0{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 0f a1{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 0f a8{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 66 c3{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: c3{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 66 cb{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: cb{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 66 c2 04 00{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: ca 04 00{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 66 c9{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: c9{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 66 c8 01 00 02{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 50{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 41 50{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 58{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 6a 01{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: ff 30{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: ff e0{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: ff 10{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: c3{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: c2 04 00{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 48 cb{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: c9{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: c8 01 00 02{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 9c{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 9d{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 0f 01 10{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 0f 01 08{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: e2 52{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: e3 50{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 74 4e{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: eb 4c{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: e8 47 00 00 00{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 48 0f a0{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 48 0f a9{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 48 98{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 48 99{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 48 ad{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 48 8c d8{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 0f 22 c0{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: a5{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 66 98{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 99{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 66 a5{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 66 83 c0 01{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 83 c0 01{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 41 83 c0 01{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 0f be c3{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 0f c7 08{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 40 88 c4{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 66 63 c3{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 66 f3 a5{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 64 67 f0 66 83 00 01{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 66 50{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 66 ff e0{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 50{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: c3{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: cb{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 66 c9{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 66 0f 01 10{{[[:space:]]}}
