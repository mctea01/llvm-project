; RUN: llvm-ml64 -filetype=s %s /Fo - | FileCheck %s

option casemap:none

vf proto vectorcall :real8, :real8, :real8, :real8, :real8, :real4
f proto :dword

.data
bytes byte 1, 2, 3, 4
r8v real8 1.0
r4v real4 2.0

.code
; VECTORCALL reals in positions 4 and 5 arrive in XMM4 and XMM5.
; CHECK-LABEL: vp:
; CHECK: movsd qword ptr [rsp + 40], xmm4
; CHECK-NEXT: movss dword ptr [rsp + 48], xmm5
; CHECK-NEXT: push rbp
vp proc vectorcall a:real8, b:real8, c:real8, d:real8, e:real8, g:real4
  movsd xmm0, e
  ret
vp endp

; CHECK-LABEL: main:
main proc
; CHECK: movsd xmm3, qword ptr [rip + r8v]
; CHECK-NEXT: movsd xmm4, qword ptr [rip + r8v]
; CHECK-NEXT: movss xmm5, dword ptr [rip + r4v]
; CHECK-NEXT: call vf@@48
  invoke vf, r8v, r8v, r8v, r8v, r8v, r4v
; CHECK: movaps xmm5, xmm7
; CHECK-NEXT: call vf@@48
  invoke vf, r8v, r8v, r8v, r8v, r8v, xmm7
; An indexed array keeps its element type.
; CHECK: movzx ecx, byte ptr [rip + bytes+1]
; CHECK-NEXT: call f
  invoke f, bytes[1]
  ret
main endp

g proto
; A 2-byte USES push leaves RSP at 6 mod 16, so the call needs 38 bytes.
; CHECK-LABEL: w16:
; CHECK: push bx
; CHECK-NEXT: sub rsp, 38
; CHECK-NEXT: call g
; CHECK-NEXT: add rsp, 38
w16 proc uses bx
  invoke g
  ret
w16 endp

; .EXIT inside a procedure returns through the epilogue.
; CHECK-LABEL: ex:
; CHECK: sub rsp, 16
; CHECK: mov eax, 0
; CHECK-NEXT: mov rsp, rbp
; CHECK-NEXT: pop rbp
; CHECK-NEXT: ret
ex proc
  local x:qword
  mov x, rax
  .exit 0
ex endp
end
