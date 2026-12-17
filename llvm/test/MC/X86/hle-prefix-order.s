## XACQUIRE or XRELEASE written before an instruction it goes with, when the
## instruction has a segment, 0x67 or 0x66 prefix of its own: F2 or F3 comes
## first, in the upstream order, which llvm-objdump reads back with every
## prefix (GNU as puts F2 or F3 after the segment, 0x67 and 0x66; both orders
## are valid). ADDR16 written after XACQUIRE still reaches the instruction,
## which takes a 16-bit displacement. Prefixes the instruction does not take
## come out in the order written, as when each is on its own line. The text
## output reads back the same.
# RUN: rm -rf %t && split-file %s %t
# RUN: llvm-mc -triple i386 -show-encoding %t/32.s | FileCheck %s --check-prefix=E32
# RUN: llvm-mc -triple i386 %t/32.s | llvm-mc -triple i386 -show-encoding | FileCheck %s --check-prefix=E32
# RUN: llvm-mc -triple i386 -filetype=obj %t/32.s | llvm-objdump -d --no-show-raw-insn - | FileCheck %s --check-prefix=D32
# RUN: llvm-mc -triple x86_64 -show-encoding %t/64.s | FileCheck %s --check-prefix=E64
# RUN: llvm-mc -triple x86_64 %t/64.s | llvm-mc -triple x86_64 -show-encoding | FileCheck %s --check-prefix=E64
# RUN: llvm-mc -triple x86_64 -filetype=obj %t/64.s | llvm-objdump -d --no-show-raw-insn - | FileCheck %s --check-prefix=D64

# E32:      xacquire # encoding: [0xf2]
# E32-NEXT: lock addw %ax, (%ebx) # encoding: [0x66,0xf0,0x01,0x03]
# E32-NEXT: xacquire # encoding: [0xf2]
# E32-NEXT: lock addl %eax, %fs:(%ebx) # encoding: [0x64,0xf0,0x01,0x03]
# E32-NEXT: xacquire # encoding: [0xf2]
# E32-NEXT: lock addl %eax, (%bx) # encoding: [0x67,0xf0,0x01,0x07]
# E32-NEXT: xrelease # encoding: [0xf3]
# E32-NEXT: lock addw %ax, (%ebx) # encoding: [0x66,0xf0,0x01,0x03]
# E32-NEXT: xrelease # encoding: [0xf3]
# E32-NEXT: movw %ax, (%ebx) # encoding: [0x66,0x89,0x03]
# E32-NEXT: xrelease # encoding: [0xf3]
# E32-NEXT: xchgw %ax, (%ebx) # encoding: [0x66,0x87,0x03]
# E32-NEXT: xrelease # encoding: [0xf3]
# E32-NEXT: movl %eax, %fs:(%ebx) # encoding: [0x64,0x89,0x03]
# E32-NEXT: xrelease movw %ax, 4660 # encoding: [0xf3,0x66,0x89,0x05,0x34,0x12,0x00,0x00]
# E32-NEXT: xrelease movl %eax, %fs:4660 # encoding: [0xf3,0x64,0x89,0x05,0x34,0x12,0x00,0x00]
# E32-NEXT: addr16 xrelease movl %eax, 4660 # encoding: [0xf3,0x67,0x89,0x06,0x34,0x12]
# E32-NEXT: xacquire # encoding: [0xf2]
# E32-NEXT: addr16 lock addl %eax, 18 # encoding: [0x67,0xf0,0x01,0x06,0x12,0x00]
# E32-NEXT: xacquire # encoding: [0xf2]
# E32-NEXT: addr16 lock addl %eax, 18 # encoding: [0x67,0xf0,0x01,0x06,0x12,0x00]
# E32-NEXT: data16 # encoding: [0x66]
# E32-NEXT: xrelease # encoding: [0xf3]
# E32-NEXT: movl %eax, (%ebx) # encoding: [0x89,0x03]
# E32-NEXT: data16 # encoding: [0x66]
# E32-NEXT: xacquire # encoding: [0xf2]
# E32-NEXT: lock addl %eax, (%ebx) # encoding: [0xf0,0x01,0x03]
# E32-NEXT: xrelease # encoding: [0xf3]
# E32-NEXT: data16 # encoding: [0x66]
# E32-NEXT: xchgl %eax, (%ebx) # encoding: [0x87,0x03]
# E32-NEXT: data16 # encoding: [0x66]
# E32-NEXT: addr16 # encoding: [0x67]
# E32-NEXT: rep movsb (%esi), %es:(%edi) # encoding: [0xf3,0xa4]
## DATA16 written after an XRELEASE the store takes goes with it, after F3.
# E32-NEXT: xrelease data16 movl %eax, 4660 # encoding: [0xf3,0x66,0x89,0x05,0x34,0x12,0x00,0x00]
# E32-NEXT: xrelease data16 movl %eax, %fs:4660 # encoding: [0xf3,0x64,0x66,0x89,0x05,0x34,0x12,0x00,0x00]
# E32-NEXT: xrelease addr16 data16 movl %eax, 4660 # encoding: [0xf3,0x67,0x66,0x89,0x06,0x34,0x12]
# E32-NEXT: data16 # encoding: [0x66]
# E32-NEXT: xrelease movl %eax, 4660 # encoding: [0xf3,0x89,0x05,0x34,0x12,0x00,0x00]
## DATA16 written twice lets the XRELEASE before it go on its own, and the
## store keeps its moffs form, in the object and in the text output alike.
# E32-NEXT: xrelease # encoding: [0xf3]
# E32-NEXT: data16 # encoding: [0x66]
# E32-NEXT: data16 # encoding: [0x66]
# E32-NEXT: movl %eax, 4660 # encoding: [0xa3,0x34,0x12,0x00,0x00]

# D32:      lock repne addw %ax, (%ebx)
# D32-NEXT: lock repne addl %eax, %fs:(%ebx)
# D32-NEXT: lock repne addl %eax, (%bx)
# D32-NEXT: lock rep addw %ax, (%ebx)
# D32-NEXT: rep movw %ax, (%ebx)
# D32-NEXT: rep xchgw %ax, (%ebx)
# D32-NEXT: rep movl %eax, %fs:(%ebx)
# D32-NEXT: rep movw %ax, 0x1234
# D32-NEXT: rep movl %eax, %fs:0x1234
# D32-NEXT: addr16 rep movl %eax, 0x1234
# D32-NEXT: addr16 lock repne addl %eax, 0x12
# D32-NEXT: addr16 lock repne addl %eax, 0x12

# E64:      xacquire # encoding: [0xf2]
# E64-NEXT: lock addw %ax, (%rbx) # encoding: [0x66,0xf0,0x01,0x03]
# E64-NEXT: xrelease # encoding: [0xf3]
# E64-NEXT: movl %eax, (%ebx) # encoding: [0x67,0x89,0x03]
# E64-NEXT: xrelease # encoding: [0xf3]
# E64-NEXT: movq %rax, %fs:(%rbx) # encoding: [0x64,0x48,0x89,0x03]

# D64:      lock repne addw %ax, (%rbx)
# D64-NEXT: rep movl %eax, (%ebx)
# D64-NEXT: rep movq %rax, %fs:(%rbx)

#--- 32.s
	xacquire lock addw %ax, (%ebx)
	xacquire lock addl %eax, %fs:(%ebx)
	xacquire lock addl %eax, (%bx)
	xrelease lock addw %ax, (%ebx)
	xrelease movw %ax, (%ebx)
	xrelease xchgw %ax, (%ebx)
	xrelease movl %eax, %fs:(%ebx)
	xrelease movw %ax, 0x1234
	xrelease movl %eax, %fs:0x1234
	addr16 xrelease movl %eax, 0x1234
	addr16 xacquire lock addl %eax, 0x12
	xacquire addr16 lock addl %eax, 0x12
	data16 xrelease movl %eax, (%ebx)
	data16 xacquire lock addl %eax, (%ebx)
	xrelease data16 xchgl %eax, (%ebx)
	data16 addr16 rep movsb
	xrelease data16 movl %eax, 0x1234
	xrelease data16 movl %eax, %fs:0x1234
	xrelease data16 addr16 movl %eax, 0x1234
	data16 xrelease movl %eax, 0x1234
	xrelease data16 data16 movl %eax, 0x1234

#--- 64.s
	xacquire lock addw %ax, (%rbx)
	xrelease movl %eax, (%ebx)
	xrelease movq %rax, %fs:(%rbx)
