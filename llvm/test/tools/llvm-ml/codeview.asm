; RUN: llvm-ml64 /Zi %s /Fo %t.obj
; RUN: llvm-readobj --codeview %t.obj | FileCheck %s --check-prefixes=CHECK,ZI
; RUN: llvm-ml64 /Zd %s /Fo %t.zd.obj
; RUN: llvm-readobj --codeview %t.zd.obj | FileCheck %s --check-prefixes=CHECK,ZD

.data
gv sdword -1
lv real8 1.0
public gv
.code
helper:
  nop
  ret
f proc
  mov eax, gv
  .if eax == 1
    inc eax
  .endif
  ret
f endp
public f
end

; ZD-NOT: S_OBJNAME
; ZI:      Kind: S_OBJNAME (0x1101)
; ZI:      Kind: S_COMPILE3 (0x113C)
; ZI-NEXT: Language: Masm (0x3)
; ZI:      Machine: X64 (0xD0)
; ZI:      Kind: S_GPROC32 (0x1110)
; ZI:      CodeSize: 0xE
; ZI:      DisplayName: f
; ZI:      Kind: S_END (0x6)
; ZI:      Kind: S_GDATA32 (0x110D)
; ZI:      Type: long (0x12)
; ZI:      DisplayName: gv
; ZI:      Kind: S_LDATA32 (0x110C)
; ZI:      Type: double (0x41)
; ZI:      DisplayName: lv

; CHECK:      ChecksumKind: SHA256 (0x3)
; CHECK:      FunctionLineTable [
; CHECK:        CodeSize: 0x2
; CHECK:        LineNumberStart: 12
; CHECK:        LineNumberStart: 13
; CHECK:      FunctionLineTable [
; CHECK-NEXT:   LinkageName: f
; CHECK:        CodeSize: 0xE
; CHECK:        LineNumberStart: 15
; CHECK:        LineNumberStart: 16
; CHECK:        LineNumberStart: 16
; CHECK:        LineNumberStart: 17
; CHECK:        LineNumberStart: 19
