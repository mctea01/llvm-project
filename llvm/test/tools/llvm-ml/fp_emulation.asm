; RUN: llvm-ml /c /FPi %s /Fo %t.obj
; RUN: llvm-objdump -d -r --triple=i386-unknown-code16 %t.obj | FileCheck %s
; RUN: llvm-ml /c %s /Fo %t2.obj
; RUN: llvm-objdump -d -r --triple=i386-unknown-code16 %t2.obj | FileCheck %s --check-prefix=NOEMU

.model small
.8087
.data
v dq 1.5
.code
start:
  fld v
  fld qword ptr es:[bx]
  fadd st, st(1)
  fwait
  fstp qword ptr ss:[bp+2]
  fild word ptr cs:[si]
  fld qword ptr ds:[bp]
  mov ax, 1
  ret
end start

; CHECK:      9b                wait
; CHECK-NEXT: IMAGE_REL_I386_DIR16 FIDRQQ
; CHECK-NEXT: dd 06 00 00       fldl
; CHECK-NEXT: IMAGE_REL_I386_DIR16 v
; CHECK-NEXT: 9b                wait
; CHECK-NEXT: IMAGE_REL_I386_DIR16 FIERQQ
; CHECK-NEXT: 26 dd 07          fldl %es:(%bx)
; CHECK-NEXT: 9b                wait
; CHECK-NEXT: IMAGE_REL_I386_DIR16 FIDRQQ
; CHECK-NEXT: d8 c1             fadd %st(1), %st
; CHECK-NEXT: 90                nop
; CHECK-NEXT: IMAGE_REL_I386_DIR16 FIWRQQ
; CHECK-NEXT: 9b                wait
; CHECK-NEXT: 9b                wait
; CHECK-NEXT: IMAGE_REL_I386_DIR16 FISRQQ
; CHECK-NEXT: 36 dd 5e 02       fstpl %ss:0x2(%bp)
; CHECK-NEXT: IMAGE_REL_I386_DIR16 FJSRQQ
; CHECK-NEXT: 9b                wait
; CHECK-NEXT: IMAGE_REL_I386_DIR16 FICRQQ
; CHECK-NEXT: 2e df 04          filds %cs:(%si)
; CHECK-NEXT: IMAGE_REL_I386_DIR16 FJCRQQ
; CHECK-NEXT: 9b                wait
; CHECK-NEXT: IMAGE_REL_I386_DIR16 FIARQQ
; CHECK-NEXT: 3e dd 46 00       fldl %ds:(%bp)
; CHECK-NEXT: IMAGE_REL_I386_DIR16 FJARQQ
; CHECK-NEXT: b8 01 00          movw $0x1, %ax
; CHECK-NEXT: c3                retw

; NOEMU-NOT:  RQQ
; NOEMU:      dd 06 00 00       fldl
; NOEMU-NOT:  RQQ
