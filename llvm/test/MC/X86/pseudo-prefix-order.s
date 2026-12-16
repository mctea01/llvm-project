## Outside NASM mode, LOCK and REP print before pseudo prefixes such as
## {disp32}, in both syntaxes. NASM output puts the pseudo prefix first; see
## test/tools/llvm-nasm/default-bnd.test.
# RUN: llvm-mc -triple=x86_64 %s | FileCheck %s --check-prefix=ATT
# RUN: llvm-mc -triple=x86_64 -output-asm-variant=1 %s | FileCheck %s --check-prefix=INTEL

# ATT:   repne {disp32} jmp back
# ATT:   lock {disp32} addl $1, 8(%rax)
# ATT:   rep {disp8} movl %eax, 1(%rax)
# INTEL: repne {disp32} jmp back
# INTEL: lock {disp32} add dword ptr [rax + 8], 1
# INTEL: rep {disp8} mov dword ptr [rax + 1], eax
{disp32} repne jmp back
{disp32} lock addl $1, 8(%rax)
{disp8} rep movl %eax, 1(%rax)
back:
ret
