; RUN: llvm-ml -filetype=s %s /Fo - | FileCheck %s

.386
.model flat, c
option casemap:none

comm buf:byte:16

POINT struct
  x sdword ?
  y sdword ?
POINT ends
OTHER struct
  pad dword ?
  x sdword ?
OTHER ends

.code
; A 16-bit USES register takes two bytes of the frame.
; CHECK-LABEL: f:
; CHECK: push ebp
; CHECK-NEXT: mov ebp, esp
; CHECK-NEXT: push bx
; CHECK-NEXT: sub esp, 4
; CHECK: mov dword ptr [ebp - 6], eax
; CHECK: lea esp, [ebp - 2]
; CHECK-NEXT: pop bx
; CHECK-NEXT: pop ebp
f proc uses bx x:dword
  local t:dword
  mov eax, x
  mov t, eax
  ret
f endp

; Conditional assembly does not end the LOCAL declarations, and COMM keeps
; its type under the decorated name.
; CHECK-LABEL: g:
; CHECK: sub esp, 4
; CHECK: mov dword ptr [ebp - 4], 1
; CHECK: mov eax, 16
g proc x:dword
  if 1
    local v:dword
  endif
  count equ 1
  mov v, count
  mov eax, sizeof buf
  ret
g endp

; POPCONTEXT ASSUMES restores the register assumptions.
assume ebx:ptr POINT
pushcontext assumes
assume ebx:ptr OTHER
; CHECK-LABEL: h:
; CHECK: mov eax, dword ptr [ebx + 4]
; CHECK: mov eax, dword ptr [ebx]
h proc
  mov eax, [ebx].x
popcontext assumes
  mov eax, [ebx].x
  ret
h endp

; POPCONTEXT ASSUMES leaves the radix alone.
; CHECK-LABEL: r:
; CHECK: mov eax, 16
r proc
pushcontext assumes
.radix 16
popcontext assumes
  mov eax, 10
.radix 10
  ret
r endp

; Parameters are replaced in statements continued with a backslash.
; CHECK-LABEL: cont:
; CHECK: mov eax, dword ptr [ebp + 8]
; CHECK: add eax, dword ptr [ebp + 12]
cont proc x:dword, y:dword
  mov eax, \
    x
  add eax, y
  ret
cont endp
end
