; RUN: llvm-mc --nasm -triple x86_64-pc-linux-gnu --nasm-preprocess-only %s | FileCheck %s
; The context stack, context-local labels and macros, and %arg, %local and
; %stacksize. The output matches nasm 3.02 -E.

%push foo
%$a: db 1
%push bar
%$a: db 2
%$$a: db 3
%define %$m 9
db %$m
%ifctx bar
db 11
%endif
%repl baz
%ifctx baz
db 12
%endif
%pop
%$a: db 4
%pop foo

; Macro calls and contexts share one counter.
%macro ctx 0
%push c
%$q: jmp %$q
%%z:
%pop
%endmacro
ctx
ctx

%push m
%arg i:word, j:dword, k:qword, b:byte, t:tword
mov ax,[i]
mov ax,[j]
mov ax,[k]
mov ax,[b]
mov ax,[t]
%assign %$localsize 0
%local x:word, y:dword, z:qword, w:byte
mov [x],ax
mov [w],ax
db %$localsize
%pop

; %arg and %local offsets carry over until the next %stacksize.
%stacksize flat64
%push n
%arg h:tword,q:dword
%assign %$localsize 3
%local l:tword, n2:dword
mov [h],ax
mov [q],ax
mov [l],ax
mov [n2],ax
db %$localsize
%pop
%stacksize large
%arg p:word
%stacksize small
%arg r:word
mov ax,[p]
mov ax,[r]

; CHECK: ..@0.a: db 1
; CHECK-NEXT: ..@1.a: db 2
; CHECK-NEXT: ..@0.a: db 3
; CHECK-NEXT: db 9
; CHECK-NEXT: db 11
; CHECK-NEXT: db 12
; CHECK-NEXT: ..@0.a: db 4
; CHECK-NEXT: ..@3.q: jmp ..@3.q
; CHECK-NEXT: ..@2.z:
; CHECK-NEXT: ..@5.q: jmp ..@5.q
; CHECK-NEXT: ..@4.z:
; CHECK-NEXT: mov ax,[(ebp+8)]
; CHECK-NEXT: mov ax,[(ebp+12)]
; CHECK-NEXT: mov ax,[(ebp+16)]
; CHECK-NEXT: mov ax,[(ebp+24)]
; CHECK-NEXT: mov ax,[(ebp+28)]
; CHECK-NEXT: mov [(ebp-4)],ax
; CHECK-NEXT: mov [(ebp-20)],ax
; CHECK-NEXT: db 20
; CHECK-NEXT: mov [(rbp+16)],ax
; CHECK-NEXT: mov [(rbp+32)],ax
; CHECK-NEXT: mov [(rbp-16)],ax
; CHECK-NEXT: mov [(rbp-24)],ax
; CHECK-NEXT: db 27
; CHECK-NEXT: mov ax,[(bp+4)]
; CHECK-NEXT: mov ax,[(bp+6)]
