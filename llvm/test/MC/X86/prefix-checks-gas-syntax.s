## NASM 3.02's prefix checks and encodings are for NASM syntax only. These
## instructions, which NASM diagnoses or encodes in its own way, keep the
## encodings of GNU as syntax (AT&T and Intel) unchanged.

# RUN: rm -rf %t && split-file %s %t && cd %t
# RUN: llvm-mc -triple i386 -show-encoding gas32.s 2>&1 | FileCheck %s --check-prefix=GAS32 --implicit-check-not=warning: --implicit-check-not=error:
# RUN: llvm-mc -triple i386 -filetype=obj gas32.s -o gas32.o
# RUN: llvm-objdump -d gas32.o | FileCheck %s --check-prefix=GAS32OBJ
# RUN: llvm-mc -triple x86_64 -show-encoding gas64.s 2>&1 | FileCheck %s --check-prefix=GAS64 --implicit-check-not=warning: --implicit-check-not=error:
# RUN: llvm-mc -triple x86_64 -filetype=obj gas64.s -o gas64.o
# RUN: llvm-objdump -d gas64.o | FileCheck %s --check-prefix=GAS64OBJ
# RUN: llvm-mc -triple i386 -show-encoding intel32.s 2>&1 | FileCheck %s --check-prefix=INTEL32 --implicit-check-not=warning: --implicit-check-not=error:
# RUN: llvm-mc -triple i386 -filetype=obj intel32.s -o intel32.o
# RUN: llvm-objdump -d intel32.o | FileCheck %s --check-prefix=INTEL32OBJ

# GAS32: repne jmp far1 # encoding: [0xf2,0xeb,A]
# GAS32: repne calll far1 # encoding: [0xf2,0xe8,A,A,A,A]
# GAS32: repne je far1 # encoding: [0xf2,0x74,A]
# GAS32: repne je near1 # encoding: [0xf2,0x74,A]
# GAS32: near1:
# GAS32: repne jmp near1 # encoding: [0xf2,0xeb,A]
# GAS32: repne retl # encoding: [0xf2,0xc3]
# GAS32: lock addl $1, (%eax) # encoding: [0xf0,0x83,0x00,0x01]
# GAS32: rep movsb (%esi), %es:(%edi) # encoding: [0xf3,0xa4]
# GAS32: repne movsb (%esi), %es:(%edi) # encoding: [0xf3,0xf2,0xa4]
# GAS32: xacquire # encoding: [0xf2]
# GAS32: lock addl $1, (%eax) # encoding: [0xf0,0x83,0x00,0x01]
# GAS32: xrelease # encoding: [0xf3]
# GAS32: movl %eax, (%ebx) # encoding: [0x89,0x03]
# GAS32: xrelease # encoding: [0xf3]
# GAS32: movl %eax, 4660 # encoding: [0xa3,0x34,0x12,0x00,0x00]
# GAS32: xrelease # encoding: [0xf3]
# GAS32: movl %eax, 4660 # encoding: [0xa3,0x34,0x12,0x00,0x00]
# GAS32: movl %eax, 4660 # encoding: [0xa3,0x34,0x12,0x00,0x00]
# GAS32: rep addps %xmm1, %xmm0 # encoding: [0xf3,0x0f,0x58,0xc1]
# GAS32: data16 # encoding: [0x66]
# GAS32: movl %ebx, %eax # encoding: [0x89,0xd8]
# GAS32: far1:
# GAS32OBJ: 0: f2 e9 06 01 00 00
# GAS32OBJ: 6: f2 e8 00 01 00 00
# GAS32OBJ: c: f2 0f 84 f9 00 00 00
# GAS32OBJ: 13: f2 74 00
# GAS32OBJ: 16: f2 eb fd
# GAS32OBJ: 19: f2 c3
# GAS32OBJ: 1b: f0
# GAS32OBJ: 1c: 83 00 01
# GAS32OBJ: 1f: f3 a4
# GAS32OBJ: 21: f3 f2 a4
# GAS32OBJ: 24: f2
# GAS32OBJ: 25: f0
# GAS32OBJ: 26: 83 00 01
# GAS32OBJ: 29: f3
# GAS32OBJ: 2a: 89 03
# GAS32OBJ: 2c: f3 a3 34 12 00 00
# GAS32OBJ: 32: f3 a3 34 12 00 00
# GAS32OBJ: 38: a3 34 12 00 00
# GAS32OBJ: 3d: f3 0f 58 c1
# GAS32OBJ: 41: 66 89 d8

# GAS64: movq %cr8, %rax # encoding: [0x44,0x0f,0x20,0xc0]
# GAS64: lock movq %cr0, %rax # encoding: [0xf0,0x0f,0x20,0xc0]
# GAS64: movq %rax, %cr8 # encoding: [0x44,0x0f,0x22,0xc0]
# GAS64: repne jmp far1 # encoding: [0xf2,0xeb,A]
# GAS64: repne je far1 # encoding: [0xf2,0x74,A]
# GAS64: es # encoding: [0x26]
# GAS64: movl %eax, (%rax) # encoding: [0x89,0x00]
# GAS64: far1:
# GAS64OBJ: 0: 44 0f 20 c0
# GAS64OBJ: 4: f0
# GAS64OBJ: 5: 0f 20 c0
# GAS64OBJ: 8: 44 0f 22 c0
# GAS64OBJ: c: f2 e9 d2 00 00 00
# GAS64OBJ: 12: f2 0f 84 cb 00 00 00
# GAS64OBJ: 19: 26 89 00

# INTEL32: repne jmp far1 # encoding: [0xf2,0xeb,A]
# INTEL32: repne calll far1 # encoding: [0xf2,0xe8,A,A,A,A]
# INTEL32: repne je far1 # encoding: [0xf2,0x74,A]
# INTEL32: lock addl $1, (%eax) # encoding: [0xf0,0x83,0x00,0x01]
# INTEL32: rep addps %xmm1, %xmm0 # encoding: [0xf3,0x0f,0x58,0xc1]
# INTEL32: xrelease # encoding: [0xf3]
# INTEL32: movl %eax, (%ebx) # encoding: [0x89,0x03]
# INTEL32: far1:
# INTEL32OBJ: 0: f2 e9 e0 00 00 00
# INTEL32OBJ: 6: f2 e8 da 00 00 00
# INTEL32OBJ: c: f2 0f 84 d3 00 00 00
# INTEL32OBJ: 13: f0
# INTEL32OBJ: 14: 83 00 01
# INTEL32OBJ: 17: f3 0f 58 c1
# INTEL32OBJ: 1b: f3
# INTEL32OBJ: 1c: 89 03

#--- gas32.s
repne jmp far1
repne call far1
repne jz far1
repne jz near1
near1:
repne jmp near1
repne ret
lock lock addl $1, (%eax)
rep rep movsb
rep repne movsb
xacquire lock addl $1, (%eax)
xrelease movl %eax, (%ebx)
xrelease
movl %eax, 0x1234
xrelease; movl %eax, 0x1234
movl %eax, 0x1234
rep addps %xmm1, %xmm0
data16 movl %ebx, %eax
.fill 200, 1, 0x90
far1:
#--- gas64.s
movq %cr8, %rax
lock movq %cr0, %rax
movq %rax, %cr8
repne jmp far1
repne jz far1
es movl %eax, (%rax)
.fill 200, 1, 0x90
far1:
#--- intel32.s
.intel_syntax noprefix
repne jmp far1
repne call far1
repne jz far1
lock lock add dword ptr [eax], 1
rep addps xmm0, xmm1
xrelease mov dword ptr [ebx], eax
.fill 200, 1, 0x90
far1:
