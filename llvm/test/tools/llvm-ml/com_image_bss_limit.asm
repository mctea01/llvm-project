; RUN: not llvm-ml /AT %s /Fo %t.obj /Fe %t.com 2>&1 | FileCheck %s

; Uninitialized data takes no space in the file but must still be
; addressable within the 64K segment.
; CHECK: error: the code and data of a .COM image must fit in 64K

.model tiny
.code
org 100h
start:
  mov ax, word ptr big
  ret
.data?
big db 0FFF0h dup (?)
end start
