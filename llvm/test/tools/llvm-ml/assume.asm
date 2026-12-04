; RUN: llvm-ml64 -filetype=s %s /Fo - | FileCheck %s

POINT struct
  x dword ?
  y dword ?
POINT ends

RECT struct
  tl POINT <>
  br POINT <>
RECT ends

.code

assume_test PROC
; CHECK-LABEL: assume_test:
  assume rcx:ptr RECT, rsi:ptr byte, rdi:word, fs:nothing
  mov [rcx].br.y, 6
; CHECK: mov dword ptr [rcx + 12], 6
  mov eax, [rcx].tl.x
; CHECK: mov eax, dword ptr [rcx]
  lea rdx, [rcx].br
; CHECK: lea rdx, [rcx + 8]
  mov [rsi], 1
; CHECK: mov byte ptr [rsi], 1
  mov [rdi+4], 2
; CHECK: mov word ptr [rdi + 4], 2
  mov dword ptr [rsi], 3
; CHECK: mov dword ptr [rsi], 3

  assume rcx:nothing
  mov eax, [rcx].RECT.br.x
; CHECK: mov eax, dword ptr [rcx + 8]
  assume nothing
  ret
assume_test ENDP

end
