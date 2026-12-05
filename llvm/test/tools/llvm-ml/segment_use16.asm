; RUN: llvm-ml -m32 -filetype=obj %s /Fo %t.obj
; RUN: llvm-objdump -d %t.obj | FileCheck %s
; RUN: llvm-objdump -d -r --triple=i386-unknown-code16 --section=code16 %t.obj | FileCheck %s --check-prefix=W16
; RUN: not llvm-ml -c /omf %s /Fo %t2.obj 2>&1 | FileCheck %s --check-prefix=OMF
; RUN: not llvm-ml -m32 -DBADREG -filetype=obj %s /Fo %t3.obj 2>&1 | FileCheck %s --check-prefix=BADREG

; A USE16 segment holds 16-bit code; the code size returns to 32 bits after
; ENDS.
f proto c :qword
fw proto c :word

code16 segment use16 'CODE'
f16 proc
  mov ax, bx
  push 1
  ret
f16 endp

; A near pointer parameter is a word.
g16 proc c p:ptr byte
  mov ax, p
  ret
g16 endp

; A qword immediate argument takes four word pushes.
h16 proc
  invoke f, 1122334455667788h
ifdef BADREG
  invoke fw, eax
endif
  ret
h16 endp

; STDCALL decoration counts 2-byte slots, matching PROC.
fs proto stdcall :word
k16 proc
  invoke fs, 5
  ret
k16 endp
code16 ends

_TEXT segment 'CODE'
f32 proc
  mov ax, bx
  ret
f32 endp
_TEXT ends
end

; CHECK-LABEL: <f16>:
; CHECK-NEXT:  89 d8
; CHECK-NEXT:  6a 01
; CHECK-NEXT:  c3
; CHECK-LABEL: <f32>:
; CHECK-NEXT:  66 89 d8
; CHECK-NEXT:  c3

; W16-LABEL: <g16>:
; W16-NEXT:  55                pushw %bp
; W16-NEXT:  89 e5             movw %sp, %bp
; W16-NEXT:  8b 46 04          movw 0x4(%bp), %ax
; W16-LABEL: <h16>:
; W16-NEXT:  68 22 11          pushw $0x1122
; W16-NEXT:  68 44 33          pushw $0x3344
; W16-NEXT:  68 66 55          pushw $0x5566
; W16-NEXT:  68 88 77          pushw $0x7788
; W16-NEXT:  e8 00 00          callw
; W16-NEXT:  IMAGE_REL_I386_REL16 _f
; W16-NEXT:  83 c4 08          addw $0x8, %sp
; W16-LABEL: <k16>:
; W16-NEXT:  6a 05             pushw $0x5
; W16-NEXT:  e8 00 00          callw
; W16-NEXT:  IMAGE_REL_I386_REL16 _fs@2

; OMF: error: /omf supports only 32-bit segments

; BADREG: error: register 'eax' is too large for an argument of 2 bytes
