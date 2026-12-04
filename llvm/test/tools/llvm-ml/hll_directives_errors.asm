; RUN: not llvm-ml64 -filetype=s %s /Fo /dev/null 2>&1 | FileCheck %s --implicit-check-not=error:

.code

foo PROC
; CHECK: :[[# @LINE + 1]]:3: error: '.endif' without matching '.if'
  .endif
; CHECK: :[[# @LINE + 1]]:3: error: '.break' outside of a loop
  .break
; CHECK: :[[# @LINE + 1]]:6: error: expected condition in '.if' directive
  .if
  .repeat
; CHECK: :[[# @LINE + 1]]:3: error: '.endw' without matching '.while'
  .endw
; CHECK: :[[# @LINE + 1]]:3: error: '.untilcxz' supports a single '==' or '!=' condition
  .untilcxz al < 5
  .if eax
  .else
; CHECK: :[[# @LINE + 1]]:3: error: '.elseif' after '.else'
  .elseif ebx
  .endif
; CHECK: :[[# @LINE + 1]]:3: error: unterminated '.while' block
  .while eax
  ret
foo ENDP
end
