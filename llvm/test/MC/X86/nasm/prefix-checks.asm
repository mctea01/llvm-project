; RUN: not llvm-mc --nasm -triple i386-pc-linux-gnu -filetype=obj -o /dev/null %s 2>&1 | FileCheck %s --implicit-check-not=warning: --implicit-check-not=error:
; NASM 3.02's prefix checks also apply in llvm-mc --nasm, where the
; diagnostics carry a column and no warning class. llvm-nasm's
; prefix-checks.test has the full set.

bits 32
rep rep movsb
; CHECK: prefix-checks.asm:[[#@LINE-1]]:5: warning: instruction has redundant prefixes
xacquire add dword [eax],1
; CHECK: prefix-checks.asm:[[#@LINE-1]]:10: warning: xacquire with this instruction requires lock
lock mov [eax],ebx
; CHECK: prefix-checks.asm:[[#@LINE-1]]:6: warning: instruction is not lockable
lock xchg [eax],ebx
; CHECK: prefix-checks.asm:[[#@LINE-1]]:6: warning: superfluous LOCK prefix on XCHG instruction
rep repne movsb
; CHECK: prefix-checks.asm:[[#@LINE-1]]:5: error: instruction has conflicting prefixes
repne call x
; CHECK: prefix-checks.asm:[[#@LINE-1]]:7: error: repne prefix is not allowed
repnz ret
; CHECK: prefix-checks.asm:[[#@LINE-1]]:7: error: repnz prefix is not allowed
x:
