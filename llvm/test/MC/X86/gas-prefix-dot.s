## A DATA16, ADDR16, XACQUIRE or XRELEASE written before the instruction on
## its line is part of the instruction, as LOCK and REP are: "." in the
## operands is the address of the first prefix, as in GNU as.
# RUN: llvm-mc -triple i386 -filetype=obj %s | llvm-objdump -d --no-show-raw-insn - | FileCheck %s

# CHECK:      0: nop
# CHECK-NEXT: 1: movw $0x1, %ax
# CHECK:      7: addr16 movl $0x7, %eax
# CHECK-NEXT: d: jmp 0x20d
# CHECK-NEXT: 11: addr16 movw $0x11, %ax
# CHECK:      18: repne movl $0x18, %eax
# CHECK-NEXT: 1e: rep movl $0x1e, %eax
# CHECK-NEXT: 24: rep movl $0x24, %eax

	nop
	data16 movl $., %eax
	addr16 movl $., %eax
	data16 jmp .+0x200
	addr16 data16 movl $., %eax
	xacquire movl $., %eax
	xrelease movl $., %eax
	rep movl $., %eax
