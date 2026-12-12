; RUN: llvm-mc --nasm -triple x86_64-pc-linux-gnu -filetype=obj -o %t %s
; RUN: llvm-objdump -d -j .t64 %t | FileCheck --check-prefix=B64 %s
; RUN: llvm-objdump -d -j .d64 %t | FileCheck --check-prefix=D64 %s
; RUN: not llvm-mc --nasm -triple x86_64-pc-linux-gnu -filetype=obj --nasm-define=ERR -o /dev/null %s 2>&1 | FileCheck %s --check-prefix=ERR
; NASM 3 APX syntax: pseudo prefixes in braces before or after the
; mnemonic, {zu}, the default flags value as {dfv=...} or an immediate,
; register pairs for PUSH2/POP2, and NASM's encoding choices (the "reg,
; r/m" opcode for EVEX ALU forms, RORX/SARX/SHLX/SHRX for {nf} rotates and
; shifts with a new destination). The .t64 section matches NASM 3.02 byte
; for byte.

%ifdef ERR
bits 64
{zu} mov ax, bx
; ERR: [[#@LINE-1]]:6: error: {zu} not applicable to this instruction
{zu} add [rbx], ax
; ERR: [[#@LINE-1]]:6: error: {zu} not applicable to this instruction
{nf} test rax, rbx
; ERR: [[#@LINE-1]]:1: error: unsupported instruction
ccmpl 16, rdx, r30
; ERR: [[#@LINE-1]]:7: error: the default flags value must be a constant from 0 to 15
ccmpl 1 rdx, r30
; ERR: [[#@LINE-1]]:9: error: expected `,' after the default flags value
dd {dfv=xf}
; ERR: [[#@LINE-1]]:9: error: invalid flag `xf' in {dfv=}
%else
ocf1 equ {dfv=of,cf}
ofcf equ ({dfv=of,sf,cf} & ~{dfv=sf})
section .t64 progbits exec
bits 64
  mov r16, r17
  add r16d, 1
  mov r31b, al
  add [r20], r21
  mov r16, [r17+r18*4]
  add rax, rbx, rcx
  sub rax, rbx, rcx
  and eax, ebx, ecx
  or ax, bx, cx
  xor al, bl, cl
  adc rax, rbx, rcx
  sbb rax, rbx, rcx
  add rax, [rbx], rcx
  add rax, rcx, [rbx]
  add rax, rbx, 500
  imul rax, rbx, rcx
  shl rax, rbx, 1
  sub r16d, r17d, 5
  {nf} add rax, rbx
  {nf}add rax, rbx
  add {nf} rax, rbx
  add{nf} rax, rbx
  {NF} ADD rax, rbx
  {nf} sub rax, rbx
  {nf} xor r16, r17
  {nf} add [rax], rbx
  {nf} imul rax, rbx
  {nf} add rax, 5
  {nf} add rax, rbx, 5
  {nf} inc rax
  {nf} ror rax, 3
  {nf} ror rax, rcx, 3
  {nf} ror rax, [rcx], 3
  {nf} sar rax, rbx, cl
  {nf} shl eax, [rbx], cl
  {evex} {nf} ror rax, rcx, 3
  {nf} mov rax, rbx
  {nf} lea rax, [rbx]
  {evex} add rax, rbx
  {evex} adc rax, rbx
  {evex} sbb eax, ebx
  {evex} add rax, [rbx]
  {evex} add [rbx], rax
  {evex} imul rax, rbx
  {rex2} mov rax, rbx
  {rex} mov eax, ebx
  {zu} setb al
  setb {zu} al
  setb eax
  setb rax
  {zu} imul ax, bx, 5
  imul {zu} ax, [rbx], 5
  {zu} imul ax, bx
  {zu} add ax, bx
  {zu} add ax, [rbx]
  {zu} add ax, 5
  {zu} add al, bl
  {zu} add eax, ebx
  {zu} add rax, rbx
  {zu} add ax, bx, cx
  {zu} inc ax
  {zu} neg ax
  {zu} shl ax, 1
  {zu} shld ax, bx, 3
  {zu} adcx eax, ebx
  ccmpz {dfv=cf} rax, rbx
  ccmpz {dfv=pf} rax, rbx
  ctestz {dfv=} rax, rbx
  ccmpl {dfv=of,cf}, rdx, r30
  ccmpl {dfv=of,cf} rdx, r30
  ccmpl 0x9, rdx, r30
  ccmpl ({dfv=of}|{dfv=cf}), rdx, r30
  ccmpl ocf1, rdx, r30
  ccmpl ofcf, rdx, r30
  cfcmovz rax, rbx
  push2 rax, rbx
  pop2 rbx, rax
  push2p rax, rbx
  pop2p rbx, rax
  push2p rax:rbx
  pop2p rax:rbx
  pushp rax
  popp rax
  jmpabs 0x1234
t64:
; B64: {{^ *[0-9a-f]+}}: d5 58 89 c8{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: d5 10 83 c0 01{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: d5 11 88 c7{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: d5 58 01 2c 24{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: d5 78 8b 04 91{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 62 f4 fc 18 03 d9{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 62 f4 fc 18 2b d9{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 62 f4 7c 18 23 d9{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 62 f4 7d 18 0b d9{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 62 f4 7c 18 32 d9{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 62 f4 fc 18 13 d9{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 62 f4 fc 18 1b d9{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 62 f4 fc 18 01 0b{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 62 f4 fc 18 03 0b{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 62 f4 fc 18 81 c3 f4 01 00{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 62 f4 fc 18 af d9{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 62 f4 fc 18 d1 e3{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 62 fc 7c 10 83 e9 05{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 62 f4 fc 0c 03 c3{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 62 f4 fc 0c 03 c3{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 62 f4 fc 0c 03 c3{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 62 f4 fc 0c 03 c3{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 62 f4 fc 0c 03 c3{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 62 f4 fc 0c 2b c3{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 62 ec fc 0c 33 c1{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 62 f4 fc 0c 01 18{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 62 f4 fc 0c af c3{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 62 f4 fc 0c 83 c0 05{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 62 f4 fc 1c 83 c3 05{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 62 f4 fc 0c ff c0{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 62 f4 fc 0c c1 c8 03{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: c4 e3 fb f0 c1 03{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: c4 e3 fb f0 01 03{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: c4 e2 f2 f7 c3{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: c4 e2 71 f7 03{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 62 f4 fc 1c c1 c9 03{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 48 89 d8{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 48 8d 03{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 62 f4 fc 08 03 c3{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 62 f4 fc 08 13 c3{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 62 f4 7c 08 1b c3{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 62 f4 fc 08 03 03{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 62 f4 fc 08 01 03{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 62 f4 fc 08 af c3{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: d5 08 89 d8{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 40 89 d8{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 62 f4 7f 18 42 c0{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 62 f4 7f 18 42 c0{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 62 f4 7f 18 42 c0{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 62 f4 7f 18 42 c0{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 62 f4 7d 18 6b c3 05{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 62 f4 7d 18 6b 03 05{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 62 f4 7d 18 af c3{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 62 f4 7d 18 03 c3{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 62 f4 7d 18 03 03{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 62 f4 7d 18 83 c0 05{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 62 f4 7c 18 02 c3{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 62 f4 7c 18 03 c3{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 62 f4 fc 18 03 c3{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 62 f4 7d 18 03 d9{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 62 f4 7d 18 ff c0{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 62 f4 7d 18 f7 d8{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 62 f4 7d 18 d1 e0{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 62 f4 7d 18 24 d8 03{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 66 0f 38 f6 c3{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 62 f4 8c 04 39 d8{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 62 f4 8c 04 39 d8{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 62 f4 84 04 85 d8{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 62 64 cc 0c 39 f2{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 62 64 cc 0c 39 f2{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 62 64 cc 0c 39 f2{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 62 64 cc 0c 39 f2{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 62 64 cc 0c 39 f2{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 62 64 cc 0c 39 f2{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 62 f4 fc 0c 44 d8{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 62 f4 7c 18 ff f3{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 62 f4 64 18 8f c0{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 62 f4 fc 18 ff f3{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 62 f4 e4 18 8f c0{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 62 f4 fc 18 ff f3{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: 62 f4 e4 18 8f c0{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: d5 08 50{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: d5 08 58{{[[:space:]]}}
; B64-NEXT: {{^ *[0-9a-f]+}}: d5 00 a1 34 12 00 00 00 00 00 00{{[[:space:]]}}

; NASM 3.02 writes c4 e3 fb f0 c1 3c here, a rotate right by 60 instead
; of 61 (64 - 3).
section .d64 progbits exec
bits 64
  {nf} rol rax, rcx, 3
d64:
; D64: {{^ *[0-9a-f]+}}: c4 e3 fb f0 c1 3d{{[[:space:]]}}
%endif
