; NASM 3.02's messages for an address size that does not suit a memory
; operand: "impossible combination of address sizes" when neither the
; mode's address size nor the other one is allowed by the prefix, the
; registers and the displacement size; then "invalid N-bit effective
; address" for registers that do not fit the address size used; then the
; LOCK and HLE warnings, and A16 in 64-bit mode or A64 outside it. A
; register-less operand warns of a displacement size that its address
; size ignores. The messages come in NASM's order.
; RUN: not llvm-mc --nasm -triple x86_64-pc-linux-gnu -filetype=obj -o /dev/null %s 2>&1 | FileCheck %s --implicit-check-not=error: --implicit-check-not=warning:

bits 64
a32 add [rbx], eax
; CHECK: address-size-errors.asm:[[#@LINE-1]]:{{[0-9]+}}: error: impossible combination of address sizes
a16 add [rbx], eax
; CHECK: address-size-errors.asm:[[#@LINE-1]]:{{[0-9]+}}: error: impossible combination of address sizes
; CHECK: address-size-errors.asm:[[#@LINE-2]]:{{[0-9]+}}: error: 16-bit addressing is not supported in 64-bit mode
a64 add [ebx], eax
; CHECK: address-size-errors.asm:[[#@LINE-1]]:{{[0-9]+}}: error: impossible combination of address sizes
; CHECK: address-size-errors.asm:[[#@LINE-2]]:{{[0-9]+}}: error: invalid 64-bit effective address
a16 add [ebx], eax
; CHECK: address-size-errors.asm:[[#@LINE-1]]:{{[0-9]+}}: error: impossible combination of address sizes
; CHECK: address-size-errors.asm:[[#@LINE-2]]:{{[0-9]+}}: error: invalid 64-bit effective address
mov eax, [bx]
; CHECK: address-size-errors.asm:[[#@LINE-1]]:{{[0-9]+}}: error: impossible combination of address sizes
; CHECK: address-size-errors.asm:[[#@LINE-2]]:{{[0-9]+}}: error: invalid 64-bit effective address
a32 mov eax, [abs 0x1234]
a64 mov eax, [abs 0x1234]
a32 lodsb
bits 32
a16 add [ebx], eax
; CHECK: address-size-errors.asm:[[#@LINE-1]]:{{[0-9]+}}: error: impossible combination of address sizes
a32 add [bx], eax
; CHECK: address-size-errors.asm:[[#@LINE-1]]:{{[0-9]+}}: error: impossible combination of address sizes
a64 add [ebx], eax
; CHECK: address-size-errors.asm:[[#@LINE-1]]:{{[0-9]+}}: error: impossible combination of address sizes
; CHECK: address-size-errors.asm:[[#@LINE-2]]:{{[0-9]+}}: error: 64-bit addressing is only supported in 64-bit mode
add [rbx], eax
; CHECK: address-size-errors.asm:[[#@LINE-1]]:{{[0-9]+}}: error: impossible combination of address sizes
; CHECK: address-size-errors.asm:[[#@LINE-2]]:{{[0-9]+}}: error: invalid 32-bit effective address
bits 16
a32 add [bx], ax
; CHECK: address-size-errors.asm:[[#@LINE-1]]:{{[0-9]+}}: error: impossible combination of address sizes
a16 add [ebx], ax
; CHECK: address-size-errors.asm:[[#@LINE-1]]:{{[0-9]+}}: error: impossible combination of address sizes
; CHECK: address-size-errors.asm:[[#@LINE-2]]:{{[0-9]+}}: error: invalid 16-bit effective address
bits 64
lock a32 add [rbx], eax
; CHECK: address-size-errors.asm:[[#@LINE-1]]:{{[0-9]+}}: error: impossible combination of address sizes
a32 add dword [rbx], lbl
; CHECK: address-size-errors.asm:[[#@LINE-1]]:{{[0-9]+}}: error: impossible combination of address sizes
lbl:
bits 32
a32 mov eax, [bx+si]
; CHECK: address-size-errors.asm:[[#@LINE-1]]:{{[0-9]+}}: error: impossible combination of address sizes
mov eax, [word 0x1234]
a32 mov eax, [word 0x1234]
; CHECK: address-size-errors.asm:[[#@LINE-1]]:{{[0-9]+}}: error: impossible combination of address sizes
; CHECK: address-size-errors.asm:[[#@LINE-2]]:{{[0-9]+}}: warning: displacement size ignored on absolute address
a16 mov eax, [dword 0x1234]
; CHECK: address-size-errors.asm:[[#@LINE-1]]:{{[0-9]+}}: error: impossible combination of address sizes
bits 16
a16 mov ax, [dword 0x1234]
; CHECK: address-size-errors.asm:[[#@LINE-1]]:{{[0-9]+}}: error: impossible combination of address sizes
; CHECK: address-size-errors.asm:[[#@LINE-2]]:{{[0-9]+}}: warning: displacement size ignored on absolute address
mov ax, [eax+bx]
; CHECK: address-size-errors.asm:[[#@LINE-1]]:{{[0-9]+}}: error: impossible combination of address sizes
; CHECK: address-size-errors.asm:[[#@LINE-2]]:{{[0-9]+}}: error: invalid 16-bit effective address
bits 64
mov eax, [word 0x12]
; CHECK: address-size-errors.asm:[[#@LINE-1]]:{{[0-9]+}}: warning: implicit DEFAULT ABS is deprecated
; CHECK: address-size-errors.asm:[[#@LINE-2]]:{{[0-9]+}}: error: impossible combination of address sizes
; CHECK: address-size-errors.asm:[[#@LINE-3]]:{{[0-9]+}}: warning: displacement size ignored on absolute address
a32 mov eax, [qword 0x12]
; CHECK: address-size-errors.asm:[[#@LINE-1]]:{{[0-9]+}}: warning: displacement size ignored on absolute address
mov eax, [ebx+rcx]
; CHECK: address-size-errors.asm:[[#@LINE-1]]:{{[0-9]+}}: error: impossible combination of address sizes
; CHECK: address-size-errors.asm:[[#@LINE-2]]:{{[0-9]+}}: error: invalid 64-bit effective address
bits 64
lock a16 lodsb
; CHECK: address-size-errors.asm:[[#@LINE-1]]:{{[0-9]+}}: error: impossible combination of address sizes
; CHECK: address-size-errors.asm:[[#@LINE-2]]:{{[0-9]+}}: warning: instruction is not lockable
; CHECK: address-size-errors.asm:[[#@LINE-3]]:{{[0-9]+}}: error: 16-bit addressing is not supported in 64-bit mode
lock a16 add [rbx], eax
; CHECK: address-size-errors.asm:[[#@LINE-1]]:{{[0-9]+}}: error: impossible combination of address sizes
; CHECK: address-size-errors.asm:[[#@LINE-2]]:{{[0-9]+}}: error: 16-bit addressing is not supported in 64-bit mode
lock a16 add [ebx], eax
; CHECK: address-size-errors.asm:[[#@LINE-1]]:{{[0-9]+}}: error: impossible combination of address sizes
; CHECK: address-size-errors.asm:[[#@LINE-2]]:{{[0-9]+}}: error: invalid 64-bit effective address
xacquire a16 add [rbx], eax
; CHECK: address-size-errors.asm:[[#@LINE-1]]:{{[0-9]+}}: error: impossible combination of address sizes
; CHECK: address-size-errors.asm:[[#@LINE-2]]:{{[0-9]+}}: warning: xacquire with this instruction requires lock
; CHECK: address-size-errors.asm:[[#@LINE-3]]:{{[0-9]+}}: error: 16-bit addressing is not supported in 64-bit mode
lock a16
; CHECK: address-size-errors.asm:[[#@LINE-1]]:{{[0-9]+}}: error: impossible combination of address sizes
; CHECK: address-size-errors.asm:[[#@LINE-2]]:{{[0-9]+}}: warning: instruction is not lockable
; CHECK: address-size-errors.asm:[[#@LINE-3]]:{{[0-9]+}}: error: 16-bit addressing is not supported in 64-bit mode
a16
; CHECK: address-size-errors.asm:[[#@LINE-1]]:{{[0-9]+}}: error: impossible combination of address sizes
; CHECK: address-size-errors.asm:[[#@LINE-2]]:{{[0-9]+}}: error: 16-bit addressing is not supported in 64-bit mode
lock a32 mov [rbx], eax
; CHECK: address-size-errors.asm:[[#@LINE-1]]:{{[0-9]+}}: error: impossible combination of address sizes
; CHECK: address-size-errors.asm:[[#@LINE-2]]:{{[0-9]+}}: warning: instruction is not lockable
lock a64 mov [ebx], eax
; CHECK: address-size-errors.asm:[[#@LINE-1]]:{{[0-9]+}}: error: impossible combination of address sizes
; CHECK: address-size-errors.asm:[[#@LINE-2]]:{{[0-9]+}}: error: invalid 64-bit effective address
xacquire a32 add [rbx], eax
; CHECK: address-size-errors.asm:[[#@LINE-1]]:{{[0-9]+}}: error: impossible combination of address sizes
; CHECK: address-size-errors.asm:[[#@LINE-2]]:{{[0-9]+}}: warning: xacquire with this instruction requires lock
bits 32
lock a64 lodsb
; CHECK: address-size-errors.asm:[[#@LINE-1]]:{{[0-9]+}}: error: impossible combination of address sizes
; CHECK: address-size-errors.asm:[[#@LINE-2]]:{{[0-9]+}}: warning: instruction is not lockable
; CHECK: address-size-errors.asm:[[#@LINE-3]]:{{[0-9]+}}: error: 64-bit addressing is only supported in 64-bit mode
lock a64 mov [ebx], eax
; CHECK: address-size-errors.asm:[[#@LINE-1]]:{{[0-9]+}}: error: impossible combination of address sizes
; CHECK: address-size-errors.asm:[[#@LINE-2]]:{{[0-9]+}}: warning: instruction is not lockable
; CHECK: address-size-errors.asm:[[#@LINE-3]]:{{[0-9]+}}: error: 64-bit addressing is only supported in 64-bit mode
lock a64 mov [rbx], eax
; CHECK: address-size-errors.asm:[[#@LINE-1]]:{{[0-9]+}}: error: impossible combination of address sizes
; CHECK: address-size-errors.asm:[[#@LINE-2]]:{{[0-9]+}}: error: invalid 32-bit effective address
bits 32
add [r8], eax
; CHECK: address-size-errors.asm:[[#@LINE-1]]:{{[0-9]+}}: error: impossible combination of address sizes
; CHECK: address-size-errors.asm:[[#@LINE-2]]:{{[0-9]+}}: error: invalid 32-bit effective address
add [rbx], eax
; CHECK: address-size-errors.asm:[[#@LINE-1]]:{{[0-9]+}}: error: impossible combination of address sizes
; CHECK: address-size-errors.asm:[[#@LINE-2]]:{{[0-9]+}}: error: invalid 32-bit effective address
add [rbx+r9], eax
; CHECK: address-size-errors.asm:[[#@LINE-1]]:{{[0-9]+}}: error: impossible combination of address sizes
; CHECK: address-size-errors.asm:[[#@LINE-2]]:{{[0-9]+}}: error: invalid 32-bit effective address
bits 16
add [rbx], ax
; CHECK: address-size-errors.asm:[[#@LINE-1]]:{{[0-9]+}}: error: impossible combination of address sizes
; CHECK: address-size-errors.asm:[[#@LINE-2]]:{{[0-9]+}}: error: invalid 16-bit effective address
a32 add [rbx], ax
; CHECK: address-size-errors.asm:[[#@LINE-1]]:{{[0-9]+}}: error: impossible combination of address sizes
; CHECK: address-size-errors.asm:[[#@LINE-2]]:{{[0-9]+}}: error: invalid 16-bit effective address
