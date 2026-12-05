; RUN: llvm-ml64 -filetype=s %s /Fo - | FileCheck %s
; RUN: llvm-ml64 %s /Fo %t.obj
; RUN: llvm-readobj --unwind %t.obj | FileCheck %s --check-prefix=UNWIND

option casemap:none
MessageBoxA proto :qword, :qword, :qword, :dword
Fn6 proto a:qword, b:dword, c:real8, d:sword, e:qword, f:byte
PFN typedef proto :qword
PPFN typedef ptr PFN
two proto :qword, :qword
vfn proto :real8, :vararg
five proto :qword, :qword, :qword, :qword, :sqword
s64 proto :sqword

.data
msg byte "hi", 0
dval real8 1.5
w16 sword -3
b8 byte 7

.code
; CHECK: .seh_proc callee
; CHECK-LABEL: callee:
; CHECK: mov qword ptr [rsp + 8], rcx
; CHECK: mov qword ptr [rsp + 16], rdx
; In a FRAME procedure the USES registers are saved above the frame, so the
; unwinder restores RSP from RBP before it pops them.
; CHECK: push rbx
; CHECK: .seh_pushreg rbx
; CHECK: push rbp
; CHECK: .seh_pushreg rbp
; CHECK: mov rbp, rsp
; CHECK: .seh_setframe rbp, 0
; CHECK: sub rsp, 40
; CHECK: .seh_stackalloc 40
; CHECK: .seh_endprologue
; CHECK: mov rax, qword ptr [rbp + 24]
; CHECK: mov dword ptr [rbp - 36], ecx
; CHECK: lea rbx, [rbp - 32]
; CHECK: cmp dword ptr [rbp - 36], 0
; CHECK: cmp dword ptr [rbp + 32], 1
; CHECK: lea rsp, [rbp]
; CHECK: pop rbp
; CHECK: pop rbx
; CHECK: ret
; CHECK: .seh_endproc
callee proc frame uses rbx a:qword, b:dword
  local buf[32]:byte, cnt:dword
  mov rax, a
  mov cnt, ecx
  lea rbx, buf
  .if cnt == 0 && b != 1
    xor eax, eax
  .endif
  ret
callee endp

; caller has no frame, so RSP is 8 mod 16 on entry: INVOKE pads by 8.
; CHECK-LABEL: caller:
caller proc
; CHECK: sub rsp, 40
; CHECK: mov rcx, 0
; CHECK: lea rdx, [rip + msg]
; CHECK: lea r8, [rip + msg]
; CHECK: mov r9d, 0
; CHECK: call MessageBoxA
; CHECK: add rsp, 40
  invoke MessageBoxA, 0, addr msg, addr msg, 0
; CHECK: sub rsp, 56
; CHECK: lea rax, [rip + msg]
; CHECK: mov qword ptr [rsp + 32], rax
; CHECK: movzx eax, byte ptr [rip + b8]
; CHECK: mov qword ptr [rsp + 40], rax
; CHECK: mov edx, 5
; CHECK: movsd xmm2, qword ptr [rip + dval]
; CHECK: movsx r9d, word ptr [rip + w16]
; CHECK: call Fn6
; CHECK: add rsp, 56
  invoke Fn6, rcx, 5, dval, w16, addr msg, b8
; CHECK: sub rsp, 40
; CHECK: mov rcx, 1
; CHECK: mov edx, eax
; CHECK: call callee
; CHECK: add rsp, 40
  invoke callee, 1, eax
; CHECK: sub rsp, 40
; CHECK: mov rcx, 1
; CHECK: call qword ptr [rbx]
; CHECK: add rsp, 40
  invoke PPFN ptr [rbx], 1
; CHECK: mov rcx, 2
; CHECK: call rax
  invoke PFN ptr rax, 2
; RSP-relative operands are rebased past the allocated call area.
; CHECK: sub rsp, 40
; CHECK: mov rcx, qword ptr [rsp + 48]
; CHECK: lea rdx, [rsp + 56]
  invoke two, qword ptr [rsp+8], addr [rsp+16]
  ret
caller endp

; A narrow signed value fills the whole qword stack slot or register.
; CHECK-LABEL: widen:
; CHECK: movsxd rax, eax
; CHECK: mov qword ptr [rsp + 32], rax
; CHECK: movsx rcx, word ptr [rip + w16]
; Variadic calls also pass register reals in the integer registers.
; CHECK: movsd xmm0, qword ptr [rip + dval]
; CHECK: movq rcx, xmm0
; CHECK: movq rdx, xmm1
; Generated numbers do not depend on the current radix.
; CHECK: sub rsp, 40
; CHECK: mov rcx, 16
; CHECK: add rsp, 40
widen proc
  invoke five, 0, 0, 0, 0, eax
  invoke s64, w16
  invoke vfn, dval, xmm1
.radix 16
  invoke s64, 10
.radix 10
  ret
widen endp

; A frame keeps RSP aligned, so no padding there.
; CHECK-LABEL: framed:
; CHECK: sub rsp, 32
; CHECK: call two
framed proc x:qword
  invoke two, x, 1
  ret
framed endp

; A 32-bit self-move zero-extends a dword into a qword parameter, and an
; array name passed as a scalar loads only its first element.
zq proto :qword
zd proto :dword
.data
elems byte 1, 2
.code
; CHECK-LABEL: zext_args:
; CHECK: mov ecx, ecx
; CHECK-NEXT: call zq
; CHECK: movzx ecx, byte ptr [rip + elems]
; CHECK-NEXT: call zd
zext_args proc
  invoke zq, ecx
  invoke zd, elems
  ret
zext_args endp

; A VARARG procedure homes every remaining register argument.
; CHECK-LABEL: varproc:
; CHECK: mov qword ptr [rsp + 8], rcx
; CHECK-NEXT: mov qword ptr [rsp + 16], rdx
; CHECK-NEXT: mov qword ptr [rsp + 24], r8
; CHECK-NEXT: mov qword ptr [rsp + 32], r9
; CHECK-NEXT: push rbp
; CHECK: mov rax, qword ptr [rbp + 24]
varproc proc count:qword, args:vararg
  mov rax, args
  ret
varproc endp

; UNWIND-LABEL: StartAddress: callee
; UNWIND: FrameRegister: RBP
; UNWIND: ALLOC_SMALL size=40
; UNWIND-NEXT: SET_FPREG reg=RBP, offset=0x0
; UNWIND-NEXT: PUSH_NONVOL reg=RBP
; UNWIND-NEXT: PUSH_NONVOL reg=RBX
end
