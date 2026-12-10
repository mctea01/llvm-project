; RUN: llvm-ml /EP %s | FileCheck %s --implicit-check-not=rept --implicit-check-not=endm --implicit-check-not=while --implicit-check-not=forc
; RUN: llvm-ml /EP %s > %t.asm
; RUN: llvm-ml -c %t.asm /Fo %t.obj

; Assembly-time loops are replaced by their expanded bodies, so the output
; assembles again.
.386
.model flat
.code
; CHECK:      nop
; CHECK-NEXT: nop
rept 2
  nop
endm
; CHECK-NEXT: push eax
; CHECK-NEXT: push ebx
for r, <eax, ebx>
  push r
endm
; CHECK-NEXT: db "a"
; CHECK-NEXT: db "b"
forc c, <ab>
  db "&c"
endm
; CHECK-NEXT: x = 0
x = 0
; CHECK-NEXT: inc ecx
; CHECK-NEXT: x = x + 1
; CHECK-NEXT: inc ecx
; CHECK-NEXT: x = x + 1
while x lt 2
  inc ecx
  x = x + 1
endm
end
