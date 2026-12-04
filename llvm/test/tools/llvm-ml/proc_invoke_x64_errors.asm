; RUN: not llvm-ml64 -filetype=s %s /Fo - 2>&1 | FileCheck %s --implicit-check-not=error:

S16 struct
  a qword ?
  b qword ?
S16 ends
sf proto :S16

.data
s S16 <>

.code
m proc
; CHECK: :[[# @LINE + 1]]:3: error: a 16-byte structure argument is passed by reference on x64
  invoke sf, s
  ret
m endp

; CHECK: :[[# @LINE + 1]]:13: error: register 'eax' cannot be saved by USES
p proc uses eax
end
