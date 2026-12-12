; RUN: llvm-mc --nasm --nasm-yasm=win64 -triple x86_64-pc-windows-msvc -filetype=obj -o %t %s
; RUN: llvm-readobj --unwind %t | FileCheck %s
; RUN: llvm-objdump -d --no-show-raw-insn -M intel %t | FileCheck %s --check-prefix=CODE
; YASM's Win64 SEH directives and the macros that wrap them. The unwind
; information and the code match yasm 1.3.0 -f win64.

bits 64
section .text
extern handler

global func
PROC_FRAME func
    push rbp
    [pushreg rbp]
    push rbx
    [pushreg rbx]
    sub rsp, 0x40
    [allocstack 0x40]
    lea rbp, [rsp+0x20]
    [setframe rbp, 0x20]
    movdqa [rsp+0x10], xmm6
    [savexmm128 xmm6, 0x10]
    mov [rsp+0x8], rsi
    [savereg rsi 0x8]
[endprolog]
    mov eax, 1
    add rsp, 0x40
    pop rbx
    pop rbp
    ret
ENDPROC_FRAME

; CHECK:      StartAddress: func (0x0)
; CHECK:        Flags [ (0x0)
; CHECK:        PrologSize: 22
; CHECK-NEXT:   FrameRegister: RBP (0x5)
; CHECK-NEXT:   FrameOffset: 0x2
; CHECK:          0x16: SAVE_NONVOL reg=RSI, offset=0x8
; CHECK-NEXT:     0x11: SAVE_XMM128 reg=XMM6, offset=0x10
; CHECK-NEXT:     0x0B: SET_FPREG reg=RBP, offset=0x20
; CHECK-NEXT:     0x06: ALLOC_SMALL size=64
; CHECK-NEXT:     0x02: PUSH_NONVOL reg=RBX
; CHECK-NEXT:     0x01: PUSH_NONVOL reg=RBP

f2:
[proc_frame f2, handler]
    push_frame code
    rex_push_reg rbx
    push_eflags
    alloc_stack 0x1000
    save_reg rsi, 0x80000
    save_xmm128 xmm7, 0x100000
    set_frame rbp
    end_prologue
    ret
ENDPROC_FRAME

; CHECK:      StartAddress: f2
; CHECK:        Flags [ (0x1)
; CHECK-NEXT:     ExceptionHandler (0x1)
; CHECK:        PrologSize: 30
; CHECK-NEXT:   FrameRegister: RBP (0x5)
; CHECK-NEXT:   FrameOffset: 0x0
; CHECK:          0x1E: SET_FPREG reg=RBP, offset=0x0
; CHECK-NEXT:     0x1B: SAVE_XMM128_FAR reg=XMM7, offset=0x100000
; CHECK-NEXT:     0x12: SAVE_NONVOL_FAR reg=RSI, offset=0x80000
; CHECK-NEXT:     0x0A: ALLOC_LARGE size=4096
; CHECK-NEXT:     0x03: ALLOC_SMALL size=8
; CHECK-NEXT:     0x02: PUSH_NONVOL reg=RBX
; CHECK-NEXT:     0x00: PUSH_MACHFRAME errcode=yes
; CHECK:        Handler: handler

PROC_FRAME f3
    set_frame rdi, 0x30
END_PROLOG
    ret
ENDPROC_FRAME

; CHECK:      StartAddress: f3
; CHECK:        PrologSize: 5
; CHECK-NEXT:   FrameRegister: RDI (0x7)
; CHECK-NEXT:   FrameOffset: 0x3
; CHECK:          0x05: SET_FPREG reg=RDI, offset=0x30

; CODE:      <f2>:
; CODE-NEXT:   22: push rbx
; CODE-NEXT:   24: pushfq
; CODE-NEXT:   sub rsp, 0x1000
; CODE-NEXT:   mov qword ptr [rsp + 0x80000], rsi
; CODE-NEXT:   movdqa xmmword ptr [rsp + 0x100000], xmm7
; CODE-NEXT:   mov rbp, rsp
; CODE-NEXT:   ret
; CODE:      <f3>:
; CODE-NEXT:   lea rdi, [rsp + 0x30]
; CODE-NEXT:   ret
