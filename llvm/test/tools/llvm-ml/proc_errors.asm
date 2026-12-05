; RUN: not llvm-ml64 -filetype=s %s /Fo - 2>&1 | FileCheck %s --implicit-check-not=error:

two proto :qword, :qword
five proto :qword, :qword, :qword, :qword, :qword
; CHECK: :[[# @LINE + 1]]:14: error: unknown type 'nosuchtype' in 'typedef' directive
BADT typedef nosuchtype

.code
f proc
; CHECK: :[[# @LINE + 1]]:3: error: 'invoke' requires a prototype for 'undefined_fn'
  invoke undefined_fn, 1
; CHECK: :[[# @LINE + 1]]:3: error: too few arguments to 'invoke' of 'two'
  invoke two, 1
; CHECK: :[[# @LINE + 1]]:3: error: too many arguments to 'invoke' of 'two'
  invoke two, 1, 2, 3
; CHECK: :[[# @LINE + 1]]:3: error: 'rcx' uses a register that 'invoke' has already overwritten while setting up arguments
  invoke two, rdx, rcx
; CHECK: :[[# @LINE + 1]]:3: error: 'rax' uses a register that 'invoke' has already overwritten while setting up arguments
  invoke five, rax, 0, 0, 0, 1
; CHECK: :[[# @LINE + 1]]:3: error: 'invoke' cannot pass the stack pointer
  invoke two, rsp, 0
  nop
; CHECK: :[[# @LINE + 1]]:3: error: LOCAL must come before the first instruction of a procedure
  local late:dword
  ret
f endp

; CHECK: :[[# @LINE + 1]]:3: error: endp outside of procedure block
g endp

; Attributes must come in order: distance, language, visibility, FRAME/USES.
; CHECK: :[[# @LINE + 1]]:16: error: expected newline in 'PROC' directive
h1 PROC PUBLIC NEAR
; CHECK: :[[# @LINE + 1]]:16: error: expected newline in 'PROC' directive
h2 PROC PUBLIC C
; CHECK: :[[# @LINE + 1]]:15: error: expected newline in 'PROC' directive
h3 PROC FRAME PUBLIC
h4 PROC
; CHECK: :[[# @LINE + 1]]:9: error: expected newline in 'ENDP' directive
h4 ENDP extra
end
