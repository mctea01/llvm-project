; RUN: llvm-ml -m32 -filetype=obj %s /Fo %t.obj
; RUN: llvm-objdump -d -r %t.obj | FileCheck %s
; RUN: llvm-readobj --symbols --sections %t.obj | FileCheck %s --check-prefix=SYM
; RUN: not llvm-ml -m32 -DBAD -filetype=obj %s /Fo %t2.obj 2>&1 | FileCheck %s --check-prefix=ERR
; RUN: not llvm-ml64 -DBAD64 -filetype=obj %s /Fo %t3.obj 2>&1 | FileCheck %s --check-prefix=ERR64

ifdef BAD64
X segment at 0
X ends
end
endif

.model flat
BIOSDATA segment at 40h
  org 17h
kbflag db ?
  org 6Ch
ticks dd ?
  public ticks
ifdef BAD
  mov eax, 1
endif
BIOSDATA ends

.code
; CHECK-LABEL: <start>:
; CHECK-NEXT: movw $0x40, %ax
; CHECK-NEXT: movb 0x17, %al
; CHECK-NEXT: movl $0x6c, %eax
; CHECK-NOT: IMAGE_REL
start:
  mov ax, BIOSDATA
  mov al, kbflag
  mov eax, offset ticks
  ret

; SYM: Name: .masm_at$BIOSDATA
; SYM: Characteristics
; SYM: IMAGE_SCN_LNK_REMOVE
; SYM: Name: BIOSDATA
; SYM-NEXT: Value: 64
; SYM-NEXT: Section: IMAGE_SYM_ABSOLUTE
; SYM: Name: kbflag
; SYM-NEXT: Value: 23
; SYM-NEXT: Section: IMAGE_SYM_ABSOLUTE
; SYM: Name: ticks
; SYM-NEXT: Value: 108
; SYM-NEXT: Section: IMAGE_SYM_ABSOLUTE
; SYM-NEXT: BaseType
; SYM-NEXT: ComplexType
; SYM-NEXT: StorageClass: External

; ERR: error: an AT segment may contain only labels, uninitialized data and ORG
; ERR64: error: AT segments are not supported in 64-bit mode
end start
