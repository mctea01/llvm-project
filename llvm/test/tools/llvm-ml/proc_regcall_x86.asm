; RUN: llvm-ml -filetype=s %s /Fo - | FileCheck %s

.model flat
.data
bv byte 3
dv real8 1.5
.code
fc proto fastcall :dword, :byte, :dword
vc proto vectorcall :dword, :real8, :real4, :dword, :dword
fp proto far c :dword

; FASTCALL: the first two small integer parameters arrive in ECX and EDX and
; are spilled to the frame; the callee pops only the stack parameters.
; CHECK: @fcp@12 = fcp
; CHECK-LABEL: fcp:
; CHECK:      sub esp, 8
; CHECK:      mov dword ptr [ebp - 4], ecx
; CHECK:      mov byte ptr [ebp - 5], dl
; CHECK:      mov eax, dword ptr [ebp - 4]
; CHECK:      movzx edx, byte ptr [ebp - 5]
; CHECK:      add eax, dword ptr [ebp + 8]
; CHECK:      ret 4
fcp proc fastcall a:dword, b:byte, c:dword
  mov eax, a
  movzx edx, b
  add eax, c
  ret
fcp endp

; VECTORCALL: floating-point parameters arrive in XMM registers.
; CHECK: vcp@@12 = vcp
; CHECK-LABEL: vcp:
; CHECK:      mov dword ptr [ebp - 4], ecx
; CHECK:      movsd qword ptr [ebp - 12], xmm0
; CHECK:      movsd xmm1, qword ptr [ebp - 12]
; CHECK:      ret{{$}}
vcp proc vectorcall x:dword, d:real8
  movsd xmm1, d
  mov eax, x
  ret
vcp endp

; FAR procedures return with RETF; parameters sit above CS.
; CHECK-LABEL: farp:
; CHECK: mov eax, dword ptr [ebp + 12]
; CHECK: retf
farp proc far c q:dword
  mov eax, q
  ret
farp endp

; CHECK-LABEL: farz:
; CHECK:      retf
farz proc far
  ret
farz endp

; CHECK-LABEL: caller:
; CHECK:      push eax
; CHECK:      mov ecx, 1
; CHECK:      movzx edx, byte ptr [bv]
; CHECK:      call @fc@12
; CHECK:      push 5
; CHECK:      mov ecx, 1
; CHECK:      movsd xmm0, qword ptr [dv]
; CHECK:      movaps xmm1, xmm3
; CHECK:      mov edx, 4
; CHECK:      call vc@@24
; CHECK:      push 7
; CHECK:      push cs
; CHECK:      call _fp
; CHECK:      add esp, 4
caller proc
  invoke fc, 1, bv, eax
  invoke vc, 1, dv, xmm3, 4, 5
  invoke fp, 7
  ret
caller endp

; MASM type names select operand sizes in any case.
myint typedef sdword
; CHECK-LABEL: sizes:
; CHECK:      movsd xmm1, qword ptr [ebp - 12]
; CHECK-NEXT: mov eax, dword ptr [ebp]
; CHECK-NEXT: mov ax, word ptr [ebp]
; CHECK-NEXT: fld qword ptr [ebp]
; CHECK-NEXT: fld tbyte ptr [ebp]
; CHECK-NEXT: mov eax, dword ptr [ebp]
sizes proc
  movsd xmm1, REAL8 PTR [ebp-12]
  mov eax, sdword ptr [ebp]
  mov ax, Word Ptr [ebp]
  fld real8 ptr [ebp]
  fld real10 ptr [ebp]
  mov eax, myint ptr [ebp]
  ret
sizes endp
end
