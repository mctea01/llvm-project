; RUN: llvm-ml -c /omf %s /Fo %t.obj
; RUN: %python %S/Inputs/omfdump.py %t.obj | FileCheck %s
; RUN: not llvm-ml64 -c /omf %s /Fo %t.obj 2>&1 | FileCheck %s --check-prefix=ERR64

; CHECK:      THEADR ok 076f6d662e61736d
; CHECK-NEXT: COMENT ok 00006c6c766d2d6d6c
; CHECK-NEXT: COMENT ok 409f6b65726e656c33322e6c6962
; CHECK-NEXT: LNAMES ok 0004464c415404434f4445044441544105434f4e535403425353055f44415441055f54455854
; _DATA: para aligned, public, use32, 9 bytes, class DATA
; CHECK-NEXT: SEGDEF32 ok 6909000000070401
; _TEXT: 21 bytes, class CODE
; CHECK-NEXT: SEGDEF32 ok 6915000000080301
; CHECK-NEXT: GRPDEF ok 02
; CHECK-NEXT: EXTDEF ok 0e5f4578697450726f63657373403400
; CHECK-NEXT: COMDEF ok 055f636f6d6d006210
; CHECK-NEXT: PUBDEF32 ok 0102065f73746172740000000000
; CHECK-NEXT: LEDATA32 ok 0100000000686900000000000000
; ptrmsg: offset of _DATA, frame FLAT
; CHECK-NEXT: FIXUPP32 ok e405140101
; CHECK-NEXT: LEDATA32 ok 0200000000b80300000068000000006800000000e800000000c3
; push offset ptrmsg (_DATA+5), push offset comm, call ExitProcess
; CHECK-NEXT: FIXUPP32 ok e40610010105000000e40b160102a410160101
; CHECK-NEXT: MODEND32 ok c1140102
; ERR64: error: /omf is only available for 32-bit code

.386
.model flat, c
ExitProcess proto stdcall :dword
includelib kernel32.lib
comm comm:byte:16
public start
.data
msg db "hi", 0
pad db 2 dup(0)
ptrmsg dd msg
.code
start:
  mov eax, 3
  push offset ptrmsg
  push offset comm
  call ExitProcess
  ret
end start
