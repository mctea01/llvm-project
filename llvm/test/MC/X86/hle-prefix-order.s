## XACQUIRE or XRELEASE written before an instruction it goes with, when the
## instruction has a segment, 0x67 or 0x66 prefix of its own: the bytes are
## in GNU as's order (segment, 0x67, 0x66, F2 or F3, LOCK), and the text
## output reads back the same. Without such a prefix the HLE prefix stays a
## statement of its own, as before.
# RUN: rm -rf %t && split-file %s %t
# RUN: llvm-mc -triple i386 -show-encoding %t/32.s | FileCheck %s --check-prefix=E32
# RUN: llvm-mc -triple i386 %t/32.s | llvm-mc -triple i386 -show-encoding | FileCheck %s --check-prefix=E32
# RUN: llvm-mc -triple x86_64 -show-encoding %t/64.s | FileCheck %s --check-prefix=E64
# RUN: llvm-mc -triple x86_64 %t/64.s | llvm-mc -triple x86_64 -show-encoding | FileCheck %s --check-prefix=E64

# E32:      xacquire lock addw %ax, (%ebx) # encoding: [0x66,0xf2,0xf0,0x01,0x03]
# E32-NEXT: xacquire lock addl %eax, %fs:(%ebx) # encoding: [0x64,0xf2,0xf0,0x01,0x03]
# E32-NEXT: xacquire lock addl %eax, (%bx) # encoding: [0x67,0xf2,0xf0,0x01,0x07]
# E32-NEXT: xrelease lock addw %ax, (%ebx) # encoding: [0x66,0xf3,0xf0,0x01,0x03]
# E32-NEXT: xrelease movw %ax, (%ebx) # encoding: [0x66,0xf3,0x89,0x03]
# E32-NEXT: xrelease movw $1, (%ebx) # encoding: [0x66,0xf3,0xc7,0x03,0x01,0x00]
# E32-NEXT: xrelease xchgw %ax, (%ebx) # encoding: [0x66,0xf3,0x87,0x03]
# E32-NEXT: xacquire xchgw %ax, (%ebx) # encoding: [0x66,0xf2,0x87,0x03]
# E32-NEXT: xrelease movl %eax, %fs:(%ebx) # encoding: [0x64,0xf3,0x89,0x03]
# E32-NEXT: xrelease movl %eax, (%bx) # encoding: [0x67,0xf3,0x89,0x07]
# E32-NEXT: xrelease movw %ax, 4660 # encoding: [0x66,0xf3,0x89,0x05,0x34,0x12,0x00,0x00]
# E32-NEXT: xacquire # encoding: [0xf2]
# E32-NEXT: lock addl %eax, (%ebx) # encoding: [0xf0,0x01,0x03]
# E32-NEXT: xrelease # encoding: [0xf3]
# E32-NEXT: movl %eax, (%ebx) # encoding: [0x89,0x03]
# E32-NEXT: addr16 xacquire lock addl %eax, 18 # encoding: [0x67,0xf2,0xf0,0x01,0x06,0x12,0x00]

# E64:      xacquire lock addw %ax, (%rbx) # encoding: [0x66,0xf2,0xf0,0x01,0x03]
# E64-NEXT: xrelease movl %eax, (%ebx) # encoding: [0x67,0xf3,0x89,0x03]
# E64-NEXT: xrelease movq %rax, %fs:(%rbx) # encoding: [0x64,0xf3,0x48,0x89,0x03]
# E64-NEXT: xacquire # encoding: [0xf2]
# E64-NEXT: lock addq %rax, (%rbx) # encoding: [0xf0,0x48,0x01,0x03]

#--- 32.s
	xacquire lock addw %ax, (%ebx)
	xacquire lock addl %eax, %fs:(%ebx)
	xacquire lock addl %eax, (%bx)
	xrelease lock addw %ax, (%ebx)
	xrelease movw %ax, (%ebx)
	xrelease movw $1, (%ebx)
	xrelease xchgw %ax, (%ebx)
	xacquire xchgw %ax, (%ebx)
	xrelease movl %eax, %fs:(%ebx)
	xrelease movl %eax, (%bx)
	xrelease movw %ax, 0x1234
	xacquire lock addl %eax, (%ebx)
	xrelease movl %eax, (%ebx)
	addr16 xacquire lock addl %eax, 0x12

#--- 64.s
	xacquire lock addw %ax, (%rbx)
	xrelease movl %eax, (%ebx)
	xrelease movq %rax, %fs:(%rbx)
	xacquire lock addq %rax, (%rbx)
