## Pseudo prefixes such as {disp32} print before LOCK and REP: the parser
## takes them only at the start of the statement, so the printed text must
## assemble back to the same bytes, in both syntaxes.
# RUN: llvm-mc -triple=x86_64 -show-encoding %s | FileCheck %s --check-prefixes=ATT,ENC
# RUN: llvm-mc -triple=x86_64 %s -o %t.att.s
# RUN: llvm-mc -triple=x86_64 -show-encoding %t.att.s | FileCheck %s --check-prefixes=ATT,ENC
# RUN: llvm-mc -triple=x86_64 -output-asm-variant=1 -show-encoding %s | FileCheck %s --check-prefixes=INTEL,ENC
# RUN: llvm-mc -triple=x86_64 -output-asm-variant=1 %s -o %t.intel.s
# RUN: llvm-mc -triple=x86_64 -x86-asm-syntax=intel -output-asm-variant=1 -show-encoding %t.intel.s | FileCheck %s --check-prefixes=INTEL,ENC

# ATT:   {disp32} repne jmp back
# INTEL: {disp32} repne jmp back
# ENC-SAME: encoding: [0xf2,0xe9,A,A,A,A]
# ATT:   {disp32} lock addl $1, 8(%rax)
# INTEL: {disp32} lock add dword ptr [rax + 8], 1
# ENC-SAME: encoding: [0xf0,0x83,0x80,0x08,0x00,0x00,0x00,0x01]
# ATT:   {disp8} rep movl %eax, 1(%rax)
# INTEL: {disp8} rep mov dword ptr [rax + 1], eax
# ENC-SAME: encoding: [0xf3,0x89,0x40,0x01]
{disp32} repne jmp back
{disp32} lock addl $1, 8(%rax)
{disp8} rep movl %eax, 1(%rax)
back:
ret
