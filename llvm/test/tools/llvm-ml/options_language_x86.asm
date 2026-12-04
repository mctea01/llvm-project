; RUN: llvm-ml /Gd -filetype=s %s /Fo - | FileCheck %s --check-prefix=C
; RUN: llvm-ml /Gz -filetype=s %s /Fo - | FileCheck %s --check-prefix=STDCALL
; RUN: llvm-ml /Gc -filetype=s %s /Fo - | FileCheck %s --check-prefix=PASCAL

.model flat
.code
; C: _f = f
; STDCALL: _f@4 = f
; PASCAL: F = f
f proc x:dword
  mov eax, x
  ret
f endp
public f
end
