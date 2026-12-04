; RUN: llvm-ml /AT %s /Fo %t.obj /Fe %t.com
; RUN: od -An -tx1 -v %t.com | FileCheck %s --check-prefix=IMG
; RUN: llvm-objdump -d -r --triple=i386-unknown-code16 %t.obj | FileCheck %s
; RUN: not llvm-ml /AT -DBADMODEL %s /Fo %t2.obj 2>&1 | FileCheck %s --check-prefix=ERR

ifdef BADMODEL
.model small
.code
  ret
end
endif

.model tiny
.code
.startup
  mov dx, offset msg
  mov ah, 9
  int 21h
  call sub1
  .exit 0

sub1 proc uses bx si x:word
  local t:word
  mov ax, x
  mov t, ax
  ret
sub1 endp

msg db "Hello$"
end

; CHECK-LABEL: <@Startup>:
; CHECK:       ba 00 00          movw $0x0, %dx
; CHECK-NEXT:  IMAGE_REL_I386_DIR16 msg
; CHECK:       e8 00 00          callw
; CHECK-NEXT:  IMAGE_REL_I386_REL16 sub1
; CHECK:       b4 4c             movb $0x4c, %ah
; CHECK-LABEL: <sub1>:
; CHECK-NEXT:  55                pushw %bp
; CHECK-NEXT:  89 e5             movw %sp, %bp
; CHECK-NEXT:  53                pushw %bx
; CHECK-NEXT:  56                pushw %si
; CHECK-NEXT:  83 ec 02          subw $0x2, %sp
; CHECK-NEXT:  8b 46 04          movw 0x4(%bp), %ax
; CHECK-NEXT:  89 46 fa          movw %ax, -0x6(%bp)
; CHECK-NEXT:  8d 66 fc          leaw -0x4(%bp), %sp
; CHECK-NEXT:  5e                popw %si
; CHECK-NEXT:  5b                popw %bx
; CHECK-NEXT:  5d                popw %bp
; CHECK-NEXT:  c3                retw

; The image starts at offset 100h; msg is at 125h, sub1 at 110h.
; IMG:      ba 25 01 b4 09 cd 21 e8 06 00 b0 00 b4 4c cd 21
; IMG-NEXT: 55 89 e5 53 56 83 ec 02 8b 46 04 89 46 fa 8d 66
; IMG-NEXT: fc 5e 5b 5d c3 48 65 6c 6c 6f 24

; ERR: error: /AT requires the TINY memory model
