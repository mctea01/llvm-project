; RUN: not llvm-mc --nasm -triple i386-pc-linux-gnu %s -o /dev/null 2>&1 | FileCheck %s --implicit-check-not=error:
; In assembly output a REPNE JMP that may be relaxed is refused: the text
; cannot say whether the JMP stays short, which decides whether NASM gives
; "repne prefix is not allowed". An explicit SHORT one is kept.

bits 32
repne jmp y
; CHECK: prefix-output-err.asm:[[#@LINE-1]]:7: error: instruction is only supported in object output
repne jmp short y
y:

; Prefixes that no printed form gives in NASM's order are refused on an
; instruction with a fixup, which cannot be written as bytes.
bits 64
lock add word [ebx+y], ax
; CHECK: prefix-output-err.asm:[[#@LINE-1]]:6: error: instruction is only supported in object output
rep movsw
lock add word [ebx], ax
