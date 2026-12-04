; Assemble a copy so that included.inc is not next to the source file.
; RUN: rm -rf %t.dir && mkdir -p %t.dir && cp %s %t.dir/errors.asm
; RUN: not llvm-ml -filetype=s %t.dir/errors.asm /Fo - 2>&1 | FileCheck %s --implicit-check-not=error:
; RUN: env INCLUDE=%S not llvm-ml -filetype=s %t.dir/errors.asm /X /Fo - 2>&1 | FileCheck %s --implicit-check-not=error:

; CHECK: :[[# @LINE + 1]]:9: error: Could not find include file 'included.inc'
include included.inc

.code

t1:
mov eax, Const

t2:
; CHECK: :[[# @LINE + 1]]:1: error: invalid instruction mnemonic 'push_pop'
push_pop ebx

end
