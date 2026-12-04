; RUN: llvm-ml64 -filetype=s %s /Fo - | FileCheck %s

DWORDS typedef dword
PBYTE typedef ptr byte
SBYTE_T typedef sbyte

COLOR record red:3, green:3=5, blue:2
FLAGS record fa:1=1, fb:7
FLAGS_T typedef FLAGS

.data
; CHECK-LABEL: t1:
; CHECK-NEXT: .long 7
t1 DWORDS 7
; CHECK-LABEL: t2:
; CHECK-NEXT: .quad 0
t2 PBYTE 0
; CHECK-LABEL: t3:
; CHECK-NEXT: .byte -1
t3 SBYTE_T -1
; CHECK-LABEL: c1:
; CHECK-NEXT: .byte 43
c1 COLOR <1, 2, 3>
; CHECK-LABEL: c2:
; CHECK-NEXT: .byte 20
c2 COLOR <>
; A TYPEDEF of a record uses that record, not another of the same size.
; CHECK-LABEL: f1:
; CHECK-NEXT: .byte 128
f1 FLAGS_T <>
; CHECK-LABEL: tb:
; CHECK-NEXT: .quad 1
; CHECK-NEXT: .zero 2
tb tbyte 1
; CHECK-LABEL: ow:
; CHECK-NEXT: .quad 2
; CHECK-NEXT: .zero 8
ow oword 2
; CHECK-LABEL: xw:
; CHECK-NEXT: .quad 3
; CHECK-NEXT: .zero 8
xw xmmword 3
; CHECK-LABEL: mm:
; CHECK-NEXT: .quad 4
mm mmword 4
; CHECK-LABEL: lbl:
; CHECK-NEXT: .short 4660
lbl label word
dw 1234h
arr dword 3 dup (0)

.code
; CHECK-LABEL: types:
types:
; CHECK-NEXT: mov eax, 4
  mov eax, sizeof DWORDS
; CHECK-NEXT: mov eax, 8
  mov eax, sizeof PBYTE
; CHECK-NEXT: mov eax, 3
  mov eax, width green
; CHECK-NEXT: mov eax, 28
  mov eax, mask green
; CHECK-NEXT: mov eax, 8
  mov eax, width COLOR
; CHECK-NEXT: mov eax, 255
  mov eax, mask COLOR
; CHECK-NEXT: mov eax, 2
  mov eax, green
; CHECK-NEXT: mov eax, 12
  mov eax, sizeof arr
; CHECK-NEXT: mov eax, 3
  mov eax, lengthof arr
; CHECK-NEXT: mov eax, 4
  mov eax, type arr
; CHECK-NEXT: mov eax, 10
  mov eax, sizeof tb
; CHECK-NEXT: mov eax, 16
  mov eax, sizeof ow
; CHECK-NEXT: mov eax, 2
  mov eax, type lbl
; CHECK-NEXT: mov ax, word ptr [rip + lbl]
  mov ax, lbl

; CHECK-LABEL: operators:
operators:
; CHECK-NEXT: mov eax, 18
  mov eax, high 1234h
; CHECK-NEXT: mov eax, 52
  mov eax, low 1234h
; CHECK-NEXT: mov eax, 4660
  mov eax, highword 12345678h
; CHECK-NEXT: mov eax, 22136
  mov eax, lowword 12345678h
; CHECK-NEXT: mov eax, 2
  mov eax, 17 mod 5
; CHECK-NEXT: mov eax, 48
  mov eax, opattr eax
; CHECK-NEXT: mov eax, 36
  mov eax, opattr 5
; CHECK-NEXT: mov eax, 42
  mov eax, opattr arr
; CHECK-NEXT: mov rax, offset arr@IMGREL
  mov rax, imagerel arr
; CHECK-NEXT: mov eax, offset arr@SECREL32
  mov eax, sectionrel arr
; CHECK-NEXT: mov eax, dword ptr [rcx + arr@IMGREL]
  mov eax, [rcx + imagerel arr]
; CHECK-LABEL: here:
; CHECK-NEXT: mov al, byte ptr [rip + here]
here equ this byte
  mov al, here

.data
; CHECK-LABEL: rva:
; CHECK-NEXT: .long arr@IMGREL
rva dd imagerel arr
end
