; RUN: not llvm-ml64 -filetype=s %s /Fo /dev/null 2>&1 | FileCheck %s --implicit-check-not=error:

.code

foo PROC
; CHECK: :[[# @LINE + 1]]:18: error: unknown type 'UNKNOWN' in 'assume' directive
  assume rcx:ptr UNKNOWN
; CHECK: :[[# @LINE + 1]]:10: error: expected register in 'assume' directive
  assume 5:byte
  assume rcx:byte
  assume rcx:nothing
; CHECK: :[[# @LINE + 1]]:13: error: Unable to lookup field reference!
  mov [rcx].x, 1
; CHECK: :[[# @LINE + 1]]:7: error: ambiguous operand size for instruction 'mov'
  mov [rcx], 1
  ret
foo ENDP
end
