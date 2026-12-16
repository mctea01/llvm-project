; RUN: not llvm-mc --nasm -triple i386-pc-linux-gnu %s -o /dev/null 2>&1 | FileCheck %s --implicit-check-not=error:
; In assembly output a REPNE JMP that may be relaxed is refused: the text
; cannot say whether the JMP stays short, which decides whether NASM gives
; "repne prefix is not allowed". An explicit SHORT one is kept.

bits 32
repne jmp y
; CHECK: prefix-output-err.asm:[[#@LINE-1]]:7: error: instruction is only supported in object output
repne jmp short y
y:

; A REP prefix in place of another mandatory prefix has no assembly form:
; the printed instruction would keep its own.
repne addss xmm0,xmm1
; CHECK: prefix-output-err.asm:[[#@LINE-1]]:7: error: instruction is only supported in object output
