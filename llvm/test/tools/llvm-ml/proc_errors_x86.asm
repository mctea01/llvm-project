; RUN: not llvm-ml -filetype=s %s /Fo - 2>&1 | FileCheck %s --implicit-check-not=error:

.model flat
fc proto fastcall :dword, :dword
fc0 proto fastcall

.code
; CHECK: :[[# @LINE + 1]]:1: error: 32-bit register calling conventions are not supported for procedures with parameters
fcp proc fastcall a:dword
  ret
fcp endp

; A FASTCALL procedure without parameters is fine.
fcz proc fastcall
  ret
fcz endp

f proc
; CHECK: :[[# @LINE + 1]]:3: error: 'invoke' does not support 32-bit register calling conventions with arguments
  invoke fc, 1, 2
  invoke fc0
  ret
f endp
end
