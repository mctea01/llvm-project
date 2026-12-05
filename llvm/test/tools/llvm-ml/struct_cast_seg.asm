; RUN: llvm-ml64 -DASMOUT -filetype=s %s /Fo - | FileCheck %s
; RUN: llvm-ml64 %s /Fo %t.obj
; RUN: llvm-objdump -d -r --x86-asm-syntax=intel %t.obj | FileCheck %s --check-prefix=OBJ

S struct
  a dword ?
  b dword ?
S ends
.data
s1 S <>
x dd 0
; CHECK: .short x@SECIDX
sx dw seg x
.code
t proc
; A structure cast applies to the whole operand, with or without
; parentheses.
; CHECK: mov eax, dword ptr [rcx + 4]
; CHECK: mov eax, dword ptr [rcx + 4]
  mov eax, S ptr [rcx].b
  mov eax, (S ptr [rcx]).b
; The difference of two addresses is a constant.
; OBJ: mov eax, 0x4
; OBJ: mov eax, 0x8
; OBJ: mov eax, 0x8
; OBJ: mov eax, 0x2
  mov eax, s1.b - s1
  mov eax, x - s1
  mov eax, offset x - offset s1
; Folding needs the object layout, so it is checked in the object only.
ifndef ASMOUT
  mov eax, (x - s1) / 4
endif
; SEG gives the section index in COFF.
; OBJ: mov ax, 0x0
; OBJ-NEXT: IMAGE_REL_AMD64_SECTION x
  mov ax, seg x
  ret
t endp
end
