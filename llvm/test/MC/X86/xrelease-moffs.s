# RUN: llvm-mc -triple i386 -show-encoding %s | FileCheck %s
# RUN: llvm-mc -triple i386 -show-encoding --defsym=CODE16=1 %s | FileCheck %s --check-prefix=C16
## The text output keeps XRELEASE on the line of the store, so it assembles
## back to the same bytes.
# RUN: llvm-mc -triple i386 %s | llvm-mc -triple i386 -show-encoding | FileCheck %s
# RUN: llvm-mc -triple i386 --defsym=CODE16=1 %s | llvm-mc -triple i386 -show-encoding | FileCheck %s --check-prefix=C16

## XRELEASE goes only with the ModRM forms of a MOV store (Intel SDM, "Hardware
## Lock Elision"), so, as in GNU as, XRELEASE on the same line as a store of the
## accumulator to a direct address gives that form instead of the moffs form.
## On a line of its own, or after ";", XRELEASE is a prefix by itself and the
## store keeps the moffs form. With a segment or 0x66 prefix the bytes are in
## GNU as's order, F3 after them.

.ifndef CODE16
# CHECK:      xrelease movl %eax, 4660 # encoding: [0xf3,0x89,0x05,0x34,0x12,0x00,0x00]
xrelease movl %eax, 0x1234
# CHECK:      xrelease movb %al, 4660 # encoding: [0xf3,0x88,0x05,0x34,0x12,0x00,0x00]
xrelease movb %al, 0x1234
# CHECK:      xrelease movw %ax, 4660 # encoding: [0x66,0xf3,0x89,0x05,0x34,0x12,0x00,0x00]
xrelease movw %ax, 0x1234
# CHECK:      xrelease movl %eax, %fs:4660 # encoding: [0x64,0xf3,0x89,0x05,0x34,0x12,0x00,0x00]
xrelease movl %eax, %fs:0x1234
# CHECK:      xrelease # encoding: [0xf3]
# CHECK-NEXT: movl %eax, 4660 # encoding: [0xa3,0x34,0x12,0x00,0x00]
xrelease; movl %eax, 0x1234
# CHECK:      xrelease # encoding: [0xf3]
# CHECK-NEXT: movl %eax, 4660 # encoding: [0xa3,0x34,0x12,0x00,0x00]
xrelease
movl %eax, 0x1234
# CHECK:      xacquire # encoding: [0xf2]
# CHECK-NEXT: movl %eax, 4660 # encoding: [0xa3,0x34,0x12,0x00,0x00]
xacquire movl %eax, 0x1234
# CHECK:      movl %eax, 4660 # encoding: [0xa3,0x34,0x12,0x00,0x00]
movl %eax, 0x1234
# CHECK:      movl 4660, %eax # encoding: [0xa1,0x34,0x12,0x00,0x00]
xrelease movl 0x1234, %eax
.intel_syntax noprefix
# CHECK:      xrelease movb %al, 4660 # encoding: [0xf3,0x88,0x05,0x34,0x12,0x00,0x00]
xrelease mov byte ptr [0x1234], al
.att_syntax
.else
.code16
# C16:      xrelease movw %ax, 4660 # encoding: [0xf3,0x89,0x06,0x34,0x12]
xrelease movw %ax, 0x1234
# C16:      xrelease movl %eax, 4660 # encoding: [0x66,0xf3,0x89,0x06,0x34,0x12]
xrelease movl %eax, 0x1234
.endif
