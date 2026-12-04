; RUN: llvm-ml64 -filetype=s %s /Fo - | FileCheck %s --check-prefixes=CHECK,DEFAULT
; RUN: llvm-ml64 /Zp4 /Zf -filetype=s %s /Fo - | FileCheck %s --check-prefixes=CHECK,ZP4

S struct
  a byte ?
  b dword ?
S ends
option fieldalign:4
T struct
  a byte ?
  b dword ?
T ends
option procalign:16

.code
; CHECK: .p2align 4
; CHECK-LABEL: f:
; DEFAULT: mov eax, 5
; ZP4: mov eax, 8
; CHECK: mov eax, 8
; CHECK: mov eax, 4
f proc
  mov eax, sizeof S
  mov eax, sizeof T
  mov eax, T.b
  ret
f endp
; CHECK: .p2align 4
; CHECK-LABEL: g:
g proc
  ret
g endp
lbl:
  ret
; DEFAULT-NOT: .globl f
; ZP4: .globl f
; ZP4: .globl g
; ZP4: .globl lbl
end
