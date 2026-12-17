; RUN: llvm-mc --nasm -triple x86_64-pc-linux-gnu -filetype=obj -o %t %s
; RUN: llvm-objdump -d -j .t32 --triple=i386-pc-linux-gnu %t | FileCheck --check-prefix=B32 %s
; RUN: llvm-objdump -d -j .t16 --triple=i386-pc-linux-code16 %t | FileCheck --check-prefix=B16 %s
; RUN: llvm-objdump -d -j .t64 %t | FileCheck --check-prefix=B64 %s
; RUN: llvm-objdump -d -j .d32 --triple=i386-pc-linux-gnu %t | FileCheck --check-prefix=D32 %s
; RUN: llvm-objdump -d -j .d16 --triple=i386-pc-linux-code16 %t | FileCheck --check-prefix=D16 %s
; RUN: not llvm-mc --nasm -triple x86_64-pc-linux-gnu -filetype=obj --nasm-define=ERR -o /dev/null %s 2>&1 | FileCheck %s --check-prefix=ERR
; As in NASM 3.02, a size on a branch target is the operand size of the
; branch, like O16/O32: BYTE means SHORT, the mode's own size (DWORD or QWORD
; in 64-bit mode) is only a hint, and STRICT asks for the near form. The
; .t sections match NASM 3.02 byte for byte.

%ifdef ERR
bits 32
jmp qword e
; ERR: [[#@LINE-1]]:5: error: instruction not supported in 32-bit mode
jmp tword e
; ERR: [[#@LINE-1]]:5: error: mismatch in operand sizes
bits 64
jmp word e
; ERR: [[#@LINE-1]]:1: error: instruction not supported in 64-bit mode
call word e
; ERR: [[#@LINE-1]]:1: error: instruction not supported in 64-bit mode
; NASM 3.02 writes 75 05 e9 00 00 here, a broken branch around a 16-bit JMP.
jz word e
; ERR: [[#@LINE-1]]:1: error: instruction not supported in 64-bit mode
e: ret
%else
section .t32 progbits exec
bits 32
  jmp dword t32
  call word t32
  call dword t32
  jmp strict dword t32
  jmp strict word t32
  jz strict word t32
  jz dword t32
  jmp byte t32
  jz byte t32
  jmp short word t32
  loop word t32
  jcxz word t32
  jmp strict t32
  jmp t32
t32:
; B32: {{^ *[0-9a-f]+}}: eb 2e{{[[:space:]]}}
; B32-NEXT: {{^ *[0-9a-f]+}}: 66 e8 2a 00{{[[:space:]]}}
; B32-NEXT: {{^ *[0-9a-f]+}}: e8 25 00 00 00{{[[:space:]]}}
; B32-NEXT: {{^ *[0-9a-f]+}}: e9 20 00 00 00{{[[:space:]]}}
; B32-NEXT: {{^ *[0-9a-f]+}}: 66 e9 1c 00{{[[:space:]]}}
; B32-NEXT: {{^ *[0-9a-f]+}}: 66 0f 84 17 00{{[[:space:]]}}
; B32-NEXT: {{^ *[0-9a-f]+}}: 74 15{{[[:space:]]}}
; B32-NEXT: {{^ *[0-9a-f]+}}: eb 13{{[[:space:]]}}
; B32-NEXT: {{^ *[0-9a-f]+}}: 74 11{{[[:space:]]}}
; B32-NEXT: {{^ *[0-9a-f]+}}: 66 eb 0e{{[[:space:]]}}
; B32-NEXT: {{^ *[0-9a-f]+}}: 66 e2 0b{{[[:space:]]}}
; B32-NEXT: {{^ *[0-9a-f]+}}: 67 66 e3 07{{[[:space:]]}}
; B32-NEXT: {{^ *[0-9a-f]+}}: e9 02 00 00 00{{[[:space:]]}}
; B32-NEXT: {{^ *[0-9a-f]+}}: eb 00{{[[:space:]]}}

section .t16 progbits exec
bits 16
  jmp word t16
  call word t16
  call dword t16
  jz strict dword t16
  jz word t16
  jmp strict t16
  jmp short dword t16
t16:
; B16: {{^ *[0-9a-f]+}}: eb 18{{[[:space:]]}}
; B16-NEXT: {{^ *[0-9a-f]+}}: e8 15 00{{[[:space:]]}}
; B16-NEXT: {{^ *[0-9a-f]+}}: 66 e8 0f 00 00 00{{[[:space:]]}}
; B16-NEXT: {{^ *[0-9a-f]+}}: 66 0f 84 08 00 00 00{{[[:space:]]}}
; B16-NEXT: {{^ *[0-9a-f]+}}: 74 06{{[[:space:]]}}
; B16-NEXT: {{^ *[0-9a-f]+}}: e9 03 00{{[[:space:]]}}
; B16-NEXT: {{^ *[0-9a-f]+}}: 66 eb 00{{[[:space:]]}}

section .t64 progbits exec
bits 64
  jmp qword t64
  jmp dword t64
  call qword t64
  call dword t64
  jmp strict qword t64
  jmp strict dword t64
  jz strict dword t64
  jz byte t64
  jz qword t64
t64:
; B64: {{^ *[0-9a-f]+}}: eb 20{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: eb 1e{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: e8 19 00 00 00{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: e8 14 00 00 00{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: e9 0f 00 00 00{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: e9 0a 00 00 00{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 0f 84 04 00 00 00{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 74 02{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 74 00{{[[:space:]]}}


; A size other than the mode's without SHORT stays short where it can, as
; in NASM 3.02 (66 eb 03, 66 74 00), and is relaxed to the near form of that
; size: E9 with 0x66 takes a 16-bit displacement in 32-bit code and a 32-bit
; one in 16-bit code.
section .d32 progbits exec
bits 32
  jmp word d32
  jz word d32
d32:
  jmp word d32far
  jz word d32far
  times 200 nop
d32far:
; D32: {{^ *[0-9a-f]+}}: 66 eb 03{{[[:space:]]}}
; D32-NEXT: {{^ *[0-9a-f]+}}: 66 74 00{{[[:space:]]}}
; D32: {{^ *[0-9a-f]+}}: 66 e9 cd 00{{[[:space:]]}}
; D32-NEXT: {{^ *[0-9a-f]+}}: 66 0f 84 c8 00{{[[:space:]]}}

section .d16 progbits exec
bits 16
  jmp dword d16
  jz dword d16
d16:
  jmp dword d16far
  jz dword d16far
  times 200 nop
d16far:
; D16: {{^ *[0-9a-f]+}}: 66 eb 03{{[[:space:]]}}
; D16-NEXT: {{^ *[0-9a-f]+}}: 66 74 00{{[[:space:]]}}
; D16: {{^ *[0-9a-f]+}}: 66 e9 cf 00 00 00{{[[:space:]]}}
; D16-NEXT: {{^ *[0-9a-f]+}}: 66 0f 84 c8 00 00 00{{[[:space:]]}}
%endif
