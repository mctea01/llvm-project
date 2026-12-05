; RUN: llvm-ml64 -filetype=s %s /Fo - | FileCheck %s
; RUN: llvm-ml64 %s /Fo %t.obj
; RUN: llvm-readobj --symbols %t.obj | FileCheck %s --check-prefix=SYMS

option casemap:none
externdef used_ext:dword
externdef unused_ext:dword
externdef defined_here:dword
comm shared_buf:byte:64
public pub_lbl

; CHECK: .comm shared_buf,64,0
; CHECK: .globl pub_lbl

; CHECK: .section .rdata,"dr"
; CHECK-NEXT: k1:
.const
k1 dd 5
; CHECK: .data
; CHECK-NEXT: defined_here:
.data
defined_here dd 1
; CHECK: .bss
; CHECK-NEXT: bss_v:
.data?
bss_v dd ?

.code
pub_lbl:
; Labels are scoped to their procedure; "name::" is visible outside it.
; CHECK-LABEL: f1:
; CHECK: mov eax, dword ptr [rip + used_ext]
; CHECK: fwd:
; CHECK: jmp done
; CHECK: done:
; CHECK: jmp fwd
; CHECK: glob:
f1 proc
  mov eax, used_ext
fwd:
  jmp done
done:
  jmp fwd
glob::
  ret
f1 endp
; CHECK-LABEL: f2:
; CHECK: [[DONE:done@[0-9]+]]:
; CHECK: jmp [[DONE]]
; CHECK: jmp glob
f2 proc
done:
  jmp done
  jmp glob
  ret
f2 endp

; GOTO inside a macro.
; CHECK-LABEL: g:
; CHECK-NOT: mov eax, 1{{$}}
; CHECK: mov eax, 2
m1 macro
  goto skip
  mov eax, 1
:skip
  mov eax, 2
endm
g:
  m1

; ML is a one-pass assembler: IF1 is true and IF2 is false.
; CHECK: mov eax, 11
; CHECK-NOT: mov eax, 22
if1
  mov eax, 11
endif
if2
  mov eax, 22
endif

; CHECK: mov eax, 16
; CHECK: mov eax, 10
pushcontext radix
.radix 16
  mov eax, 10
popcontext radix
  mov eax, 10

; SYMS-NOT: Name: unused_ext
; SYMS-LABEL: Name: shared_buf
; SYMS: StorageClass: External
; SYMS-LABEL: Name: pub_lbl
; SYMS: StorageClass: External
; SYMS-LABEL: Name: defined_here
; SYMS: StorageClass: External
; SYMS-LABEL: Name: f1
; SYMS: StorageClass: External
; SYMS-LABEL: Name: used_ext
; SYMS: Section: IMAGE_SYM_UNDEFINED
; SYMS: StorageClass: External
; SYMS-LABEL: Name: glob
; SYMS: StorageClass: Static
; SYMS-NOT: Name: unused_ext
end
