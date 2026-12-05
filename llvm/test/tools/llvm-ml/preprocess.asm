; RUN: llvm-ml /EP %s | FileCheck %s --implicit-check-not=mymac --implicit-check-not=endm --implicit-check-not=if

.386
.model flat, stdcall
ext proto
greeting textequ <"hi">
mymac macro x
  mov eax, x
endm
.data
; CHECK: msg db "hi", 0
msg db greeting, 0
.code
; CHECK: start proc
start proc
; CHECK-NEXT: mov eax, 5
  mymac 5
ifdef UNDEFINED
  nop
else
; CHECK-NEXT: inc eax
  inc eax
endif
; CHECK-NEXT: call ext
  call ext
; CHECK-NEXT: ret
  ret
start endp
end
