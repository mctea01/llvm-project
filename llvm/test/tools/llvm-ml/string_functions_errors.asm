; RUN: not llvm-ml64 -filetype=s %s /Fo /dev/null 2>&1 | FileCheck %s --implicit-check-not=error:

.code

; CHECK: :[[# @LINE + 2]]:27: error: start position out of range in '@SubStr'
; CHECK: :[[# @LINE + 1]]:28: error: expected <text> in 'textequ' directive
t1 textequ @SubStr(<abc>, 0)
; CHECK: :[[# @LINE + 2]]:27: error: length out of range in '@SubStr'
; CHECK: :[[# @LINE + 1]]:31: error: expected <text> in 'textequ' directive
t2 textequ @SubStr(<abc>, 2, 5)
; CHECK: :[[# @LINE + 1]]:12: error: expected text item in 'sizestr'
n1 sizestr 5
end
