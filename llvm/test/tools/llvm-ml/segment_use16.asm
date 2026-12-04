; RUN: llvm-ml -m32 -filetype=obj %s /Fo %t.obj
; RUN: llvm-objdump -d %t.obj | FileCheck %s

; A USE16 segment holds 16-bit code; the code size returns to 32 bits after
; ENDS.
code16 segment use16 'CODE'
f16 proc
  mov ax, bx
  push 1
  ret
f16 endp
code16 ends

_TEXT segment 'CODE'
f32 proc
  mov ax, bx
  ret
f32 endp
_TEXT ends
end

; CHECK-LABEL: <f16>:
; CHECK-NEXT:  89 d8
; CHECK-NEXT:  6a 01
; CHECK-NEXT:  c3
; CHECK-LABEL: <f32>:
; CHECK-NEXT:  66 89 d8
; CHECK-NEXT:  c3
