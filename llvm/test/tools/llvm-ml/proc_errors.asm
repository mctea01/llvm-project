; RUN: not llvm-ml64 -filetype=s %s /Fo - 2>&1 | FileCheck %s --implicit-check-not=error:

two proto :qword, :qword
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
; CHECK: :[[# @LINE + 1]]:3: error: register 'rcx' is overwritten by an earlier 'invoke' argument
  invoke two, rdx, rcx
  nop
; CHECK: :[[# @LINE + 1]]:3: error: LOCAL must come before the first instruction of a procedure
  local late:dword
  ret
f endp

; CHECK: :[[# @LINE + 1]]:1: error: endp outside of procedure block
g endp
end
