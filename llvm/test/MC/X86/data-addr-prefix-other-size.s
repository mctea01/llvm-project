## data16/data32 on a relaxable jmp/jcc (AT&T and Intel syntax), data16 on
## a call in 32-bit mode, addr16/addr32 on a moffs mov, and addr16 on a ModRM
## operand without registers in 32-bit mode (a disp16 address), give the
## operand or address the size the prefix asks for. The bytes match GNU as.
# RUN: rm -rf %t && split-file %s %t
# RUN: llvm-mc -triple i386 -filetype=obj %t/32.s | llvm-objdump -d - | FileCheck %s --check-prefix=O32
# RUN: llvm-mc -triple i386 %t/32.s | FileCheck %s --check-prefix=T32
# RUN: llvm-mc -triple i386 %t/32.s | llvm-mc -triple i386 -filetype=obj | llvm-objdump -d - | FileCheck %s --check-prefix=O32
## Intel syntax output writes the prefixes too and reads back the same.
# RUN: llvm-mc -triple i386 -output-asm-variant=1 %t/32.s | llvm-mc -triple i386 -x86-asm-syntax=intel -filetype=obj | llvm-objdump -d - | FileCheck %s --check-prefix=O32
# RUN: llvm-mc -triple i386 -filetype=obj %t/16.s | llvm-objdump -d --triple=i386-linux-code16 - | FileCheck %s --check-prefix=O16
# RUN: llvm-mc -triple i386 %t/16.s | FileCheck %s --check-prefix=T16
# RUN: llvm-mc -triple i386 %t/16.s | llvm-mc -triple i386 -filetype=obj | llvm-objdump -d --triple=i386-linux-code16 - | FileCheck %s --check-prefix=O16
# RUN: llvm-mc -triple i386 -filetype=obj %t/intel16.s | llvm-objdump -d --triple=i386-linux-code16 - | FileCheck %s --check-prefix=I16
# RUN: llvm-mc -triple i386 -output-asm-variant=1 %t/intel16.s | llvm-mc -triple i386 -x86-asm-syntax=intel -filetype=obj | llvm-objdump -d --triple=i386-linux-code16 - | FileCheck %s --check-prefix=I16
# RUN: llvm-mc -triple x86_64 -filetype=obj %t/64.s | llvm-objdump -d - | FileCheck %s --check-prefix=O64
# RUN: llvm-mc -triple x86_64 %t/64.s | FileCheck %s --check-prefix=T64
## llvm-mc reads the printed "addr32 movl %eax, 4660" back as the longer
## ModRM form (67 89 04 25 ...), which is also valid; GNU as picks a3.

# O32:      0: 66 eb 03
# O32-NEXT: 3: 66 74 00
# O32:      6: 66 e9 cd 00
# O32-NEXT: a: 66 0f 84 c8 00
# O32:      d8: 67 a3 34 12
# O32-NEXT: dc: 67 a0 34 12
# O32-NEXT: e0: 67 03 06 12 00
# O32-NEXT: e5: 67 ff 06 34 12
# O32-NEXT: ea: 67 c7 06 10 00 05 00 00 00
## More than one prefix on the line: all of them are applied, 67 then 66 in
## GNU as's order. XRELEASE stays first, in the upstream order that
## llvm-objdump reads (GNU as puts it after 67 and 66).
# O32-NEXT: f3: 67 66 a3 34 12
# O32-NEXT: f8: 67 66 a3 34 12
# O32-NEXT: fd: f3 67 89 06 34 12 addr16 rep movl %eax, 0x1234
# O32-NEXT: 103: f3 67 89 06 34 12 addr16 rep movl %eax, 0x1234
# O32-NEXT: 109: f3 67 66 89 06 34 12 addr16 rep movw %ax, 0x1234
# O32-NEXT: 110: 67 66 83 06 34 12 01
# O32-NEXT: 117: 67 66 ff 06 34 12
# O32-NEXT: 11d: 66 e8 00 00
# O32:      121: 90
## A DATA16 the instruction does not need is kept, as on its own line.
## XRELEASE before a locked instruction stays first too.
# O32-NEXT: 122: 67 66 66 a3 34 12
# O32-NEXT: 128: f3 67 f0 01 06 12 00 addr16 lock rep addl %eax, 0x12
# O32-NEXT: 12f: f3 64 f0 01 03 lock rep addl %eax, %fs:(%ebx)
# T32:      data16 jmp a
# T32-NEXT: data16 je a
# T32:      data16 jmp b
# T32-NEXT: data16 je b
# T32:      addr16 movl %eax, 4660
# T32-NEXT: addr16 movb 4660, %al
# T32-NEXT: addr16 addl 18, %eax
# T32-NEXT: addr16 incl 4660
# T32-NEXT: addr16 movl $5, 16
# T32-NEXT: addr16 data16 movl %eax, 4660
# T32-NEXT: addr16 data16 movl %eax, 4660
# T32-NEXT: addr16 xrelease movl %eax, 4660
# T32-NEXT: addr16 xrelease movl %eax, 4660
# T32-NEXT: addr16 data16 xrelease movl %eax, 4660
# T32-NEXT: addr16 data16 addl $1, 4660
# T32-NEXT: addr16 data16 incl 4660
# T32-NEXT: callw c
# T32:      addr16 data16 movw %ax, 4660
# T32-NEXT: xrelease
# T32-NEXT: addr16 lock addl %eax, 18
# T32-NEXT: xrelease
# T32-NEXT: lock addl %eax, %fs:(%ebx)

# O16:      0: 66 eb 03
# O16-NEXT: 3: 66 74 00
# O16:      6: 66 e9 cf 00 00 00
# O16-NEXT: c: 66 0f 84 c8 00 00 00
# T16:      data32 jmp a
# T16-NEXT: data32 je a
# T16:      data32 jmp b
# T16-NEXT: data32 je b

# I16:      0: 66 eb 03
# I16-NEXT: 3: 66 74 00
# I16:      6: 66 e9 d5 00 00 00
# I16-NEXT: c: 66 0f 84 ce 00 00 00
# I16-NEXT: 13: 66 e8 c8 00 00 00

# O64:      0: 67 a3 34 12 00 00
# O64-NEXT: 6: 67 a0 34 12 00 00
# T64:      addr32 movl %eax, 4660
# T64-NEXT: addr32 movb 4660, %al

#--- 32.s
	.code32
	data16 jmp a
	data16 je a
a:	data16 jmp b
	data16 je b
	.fill 200,1,0x90
b:	nop
	addr16 movl %eax, 0x1234
	addr16 movb 0x1234, %al
	addr16 addl 0x12, %eax
	addr16 incl 0x1234
	addr16 movl $5, 0x10
	addr16 data16 movl %eax, 0x1234
	data16 addr16 movl %eax, 0x1234
	addr16 xrelease movl %eax, 0x1234
	xrelease addr16 movl %eax, 0x1234
	xrelease data16 addr16 movl %eax, 0x1234
	addr16 data16 addl $1, 0x1234
	data16 addr16 incl 0x1234
	data16 call c
c:	nop
	addr16 data16 movw %ax, 0x1234
	addr16 xrelease lock addl %eax, 0x12
	xrelease lock addl %eax, %fs:(%ebx)

#--- 16.s
	.code16
	data32 jmp a
	data32 je a
a:	data32 jmp b
	data32 je b
	.fill 200,1,0x90
b:	nop

#--- intel16.s
	.intel_syntax noprefix
	.code16
	data32 jmp a
	data32 je a
a:	data32 jmp b
	data32 je b
	data32 call b
	.fill 200,1,0x90
b:	nop

#--- 64.s
	addr32 movabsl %eax, 0x1234
	addr32 movabsb 0x1234, %al
