## data16/data32 on a relaxable jmp/jcc, addr16/addr32 on a moffs mov, and
## addr16 on a ModRM operand without registers in 32-bit mode (a disp16
## address), give the operand or address the size the prefix asks for. The
## bytes match GNU as.
# RUN: rm -rf %t && split-file %s %t
# RUN: llvm-mc -triple i386 -filetype=obj %t/32.s | llvm-objdump -d - | FileCheck %s --check-prefix=O32
# RUN: llvm-mc -triple i386 %t/32.s | FileCheck %s --check-prefix=T32
# RUN: llvm-mc -triple i386 %t/32.s | llvm-mc -triple i386 -filetype=obj | llvm-objdump -d - | FileCheck %s --check-prefix=O32
# RUN: llvm-mc -triple i386 -filetype=obj %t/16.s | llvm-objdump -d --triple=i386-linux-code16 - | FileCheck %s --check-prefix=O16
# RUN: llvm-mc -triple i386 %t/16.s | FileCheck %s --check-prefix=T16
# RUN: llvm-mc -triple i386 %t/16.s | llvm-mc -triple i386 -filetype=obj | llvm-objdump -d --triple=i386-linux-code16 - | FileCheck %s --check-prefix=O16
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
# T32:      data16 jmp a
# T32-NEXT: data16 je a
# T32:      data16 jmp b
# T32-NEXT: data16 je b
# T32:      addr16 movl %eax, 4660
# T32-NEXT: addr16 movb 4660, %al
# T32-NEXT: addr16 addl 18, %eax
# T32-NEXT: addr16 incl 4660
# T32-NEXT: addr16 movl $5, 16

# O16:      0: 66 eb 03
# O16-NEXT: 3: 66 74 00
# O16:      6: 66 e9 cf 00 00 00
# O16-NEXT: c: 66 0f 84 c8 00 00 00
# T16:      data32 jmp a
# T16-NEXT: data32 je a
# T16:      data32 jmp b
# T16-NEXT: data32 je b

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

#--- 16.s
	.code16
	data32 jmp a
	data32 je a
a:	data32 jmp b
	data32 je b
	.fill 200,1,0x90
b:	nop

#--- 64.s
	addr32 movabsl %eax, 0x1234
	addr32 movabsb 0x1234, %al
