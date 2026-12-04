; RUN: llvm-ml -filetype=s %s /Fo - | FileCheck %s

.386
.model flat, stdcall
option casemap:none

ExitProcess proto :dword
MessageBoxA proto hwnd:dword, text:ptr byte, caption:ptr byte, flags:dword
wsprintfA proto c :ptr byte, :ptr byte, :vararg
qfun proto c :qword
includelib kernel32.lib

POINT struct
  x sdword ?
  y sdword ?
POINT ends

.data
msg byte "hi", 0
qv qword 0
w16 sword -2

.code
; A PROC without a PROTO keeps its source name and gets a decorated alias.
; CHECK: _add2@8 = add2
; CHECK: .globl _add2@8
; CHECK-LABEL: add2:
; CHECK: push ebp
; CHECK: mov ebp, esp
; CHECK: push ebx
; CHECK: sub esp, 12
; CHECK: mov eax, dword ptr [ebp + 8]
; CHECK: add eax, dword ptr [ebp + 12]
; CHECK: mov dword ptr [ebp - 8], eax
; CHECK: mov dword ptr [ebp - 16], eax
; CHECK: lea ebx, [ebp - 16]
; CHECK: mov eax, 8
; CHECK: lea esp, [ebp - 4]
; CHECK: pop ebx
; CHECK: pop ebp
; CHECK: ret 8
add2 proc uses ebx a:dword, b:dword
  local tmp:dword, p:POINT
  mov eax, a
  add eax, b
  mov tmp, eax
  mov p.x, eax
  lea ebx, p
  mov eax, sizeof p
  ret
add2 endp

; CHECK: _cfun = cfun
; CHECK: .globl _cfun
; CHECK-LABEL: cfun:
; CHECK: push ebp
; CHECK: mov eax, dword ptr [ebp + 8]
; CHECK: pop ebp
; CHECK: ret{{$}}
cfun proc c x:dword
  mov eax, x
  ret
cfun endp

; CHECK-LABEL: start:
start:
; CHECK: push 2
; CHECK: push 1
; CHECK: call add2
  invoke add2, 1, 2
; CHECK: push 0
; CHECK: push offset msg
; CHECK: push offset msg
; CHECK: push 0
; CHECK: call _MessageBoxA@16
  invoke MessageBoxA, 0, addr msg, offset msg, 0
; CHECK: push 5
; CHECK: push eax
; CHECK: push offset msg
; CHECK: push offset msg
; CHECK: call _wsprintfA
; CHECK: add esp, 16
  invoke wsprintfA, addr msg, addr msg, eax, 5
; CHECK: push 7
; CHECK: call cfun
; CHECK: add esp, 4
  invoke cfun, 7
; CHECK: movsx eax, word ptr [w16]
; CHECK: push eax
; CHECK: call cfun
; CHECK: add esp, 4
  invoke cfun, w16
; CHECK: push dword ptr [qv+4]
; CHECK: push dword ptr [qv]
; CHECK: call _qfun
; CHECK: add esp, 8
  invoke qfun, qv
; ESP-relative operands follow the pushes.
; CHECK: push dword ptr [esp + 12]
; CHECK: push dword ptr [esp + 12]
; CHECK: call _qfun
  invoke qfun, qword ptr [esp+8]
; A narrower source is extended to the qword parameter, never read past.
; CHECK: movsx eax, word ptr [w16]
; CHECK-NEXT: push eax
; CHECK-NEXT: push eax
; CHECK-NEXT: sar dword ptr [esp + 4], 31
; CHECK-NEXT: call _qfun
  invoke qfun, w16
; CHECK: mov eax, ecx
; CHECK-NEXT: push eax
; CHECK-NEXT: push eax
; CHECK-NEXT: mov dword ptr [esp + 4], 0
; CHECK-NEXT: call _qfun
  invoke qfun, ecx
; CHECK: push 0
; CHECK: call _ExitProcess@4
  invoke ExitProcess, 0

; CHECK: .section .drectve,"yni"
; CHECK: .ascii " /DEFAULTLIB:kernel32.lib"
; CHECK: .section .drectve,"yni"
; CHECK: .ascii " /ENTRY:start"
end start
