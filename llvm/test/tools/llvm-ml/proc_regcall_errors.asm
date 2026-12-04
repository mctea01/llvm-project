; RUN: not llvm-ml -filetype=s %s /Fo - 2>&1 | FileCheck %s --implicit-check-not=error:

.model flat
fc proto fastcall :dword, :dword
.code
f proc
; CHECK: :[[# @LINE + 1]]:3: error: 'ecx' uses a register that 'invoke' has already overwritten while setting up arguments
  invoke fc, 1, ecx
  ret
f endp
end
