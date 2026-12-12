; RUN: llvm-mc --nasm -triple x86_64-pc-linux-gnu -filetype=obj -o %t %s
; RUN: llvm-objdump -d -j .t16 --triple=i386-pc-linux-code16 %t | FileCheck --check-prefix=B16 %s
; RUN: llvm-objdump -d -j .t32 --triple=i386-pc-linux-gnu %t | FileCheck --check-prefix=B32 %s
; RUN: llvm-objdump -d -j .t64 %t | FileCheck --check-prefix=B64 %s
; RUN: not llvm-mc --nasm -triple x86_64-pc-linux-gnu -filetype=obj --nasm-define=ERR -o /dev/null %s 2>&1 | FileCheck %s --check-prefix=ERR --implicit-check-not=error:
; Far jumps and calls: "jmp seg:off" and "jmp far [mem]". The bytes match
; NASM 3.02 (and NASM 2.16.01, except where noted).

section .t16 progbits exec
bits 16
  jmp 0x1234:0x5678
; B16: ea 78 56 34 12
  call 0x10:0x20
; B16: 9a 20 00 10 00
  jmp dword 0x10:0x12345678
; B16: 66 ea 78 56 34 12 10 00
  call far dword [bx]
; B16: 66 ff 1f
  jmp far [bx+2]
; B16: ff 6f 02
  call far [si]
; B16: ff 1c

section .t32 progbits exec
bits 32
  jmp 0x08:0x12345678
; B32: ea 78 56 34 12 08 00
  jmp word 0x08:0x1234
; B32: 66 ea 34 12 08 00
  call 0x08:0x10
; B32: 9a 10 00 00 00 08 00
  jmp far [eax]
; B32: ff 28
  call far word [eax]
; B32: 66 ff 18
  o16 jmp far [eax]
; B32: 66 ff 28
; NASM 3 also takes FAR with seg:off (NASM 2.16 rejects it).
  jmp far 0x10:0x20
; B32: ea 20 00 00 00 10 00
  call far 0x10:0x20
; B32: 9a 20 00 00 00 10 00
  jmp far word 0x10:0x20
; B32: 66 ea 20 00 10 00

section .t64 progbits exec
bits 64
; In 64-bit mode the default far pointer is m16:64, as in NASM.
  jmp far [rax]
; B64: 48 ff 28
  call far [rbx+8]
; B64: 48 ff 5b 08
  jmp far qword [rax]
; B64: 48 ff 28
  jmp far dword [rax]
; B64: ff 28

%ifdef ERR
section .e progbits exec
bits 64
  jmp 0x10:0x20
; ERR: far-branch.asm:[[#@LINE-1]]:{{[0-9]+}}: error: instruction not supported in 64-bit mode
bits 32
  jmp far lbl
; ERR: far-branch.asm:[[#@LINE-1]]:{{[0-9]+}}: error: output format does not support segment base references
lbl:
  jmp far qword [eax]
; ERR: far-branch.asm:[[#@LINE-1]]:{{[0-9]+}}: error: instruction not supported in 32-bit mode
  nop far
; ERR: far-branch.asm:[[#@LINE-1]]:{{[0-9]+}}: error: FAR is only valid on JMP and CALL
%endif
