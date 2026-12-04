; RUN: llvm-ml64 -filetype=s %s /Fo - | FileCheck %s

P2 struct
  x word ?
  y word ?
P2 ends
S struct
  whole label dword
  lo word 1
  hi word 2
  pt label P2
  a word 3
  b word 4
  struct
    inner label byte
    c dword 5
  ends
S ends
.data
; LABEL fields take no storage or initializer.
; CHECK-LABEL: v:
; CHECK-NEXT: .short 10
; CHECK-NEXT: .short 20
; CHECK-NEXT: .short 30
; CHECK-NEXT: .short 40
; CHECK-NEXT: .long 50
v S <10, 20, 30, 40, 50>
.code
; CHECK-LABEL: t:
; CHECK: mov eax, dword ptr [rip + v]
; CHECK: mov ax, word ptr [rip + v+6]
; CHECK: mov al, byte ptr [rip + v+8]
; CHECK: mov eax, dword ptr [rcx]
; CHECK: mov eax, 12
t proc
  mov eax, v.whole
  mov ax, v.pt.y
  mov al, v.inner
  mov eax, [rcx].S.whole
  mov eax, sizeof S
  ret
t endp
end
