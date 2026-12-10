; RUN: llvm-mc --nasm -triple x86_64-pc-linux-gnu --nasm-preprocess-only %s | FileCheck %s
; Expected output matches nasm 2.16.01 -E.

; Macro arguments are expanded before %+ pastes them.
%define A foo
%define CAT(a,b) a %+ b
db CAT(A,1)
; CHECK: db foo1
%define foo1 bar
db CAT(A,1)
; CHECK-NEXT: db bar
%define B(x) x
%define x 9
db B(x)
; CHECK-NEXT: db 9

; A case-sensitive definition shadows only its own spelling.
%idefine FOO 1
%define foo 2
db FOO, foo, Foo
; CHECK-NEXT: db 1, 2, 1
%ifdef Foo
db 8
%endif
; CHECK-NEXT: db 8
%undef foo
db FOO, foo
; CHECK-NEXT: db FOO, foo

; An insensitive definition replaces earlier sensitive ones in every spelling.
%define BAR 1
%define Bar 3
%idefine bar 2
db BAR, bar, Bar
; CHECK-NEXT: db 2, 2, 2

; "F()" passes one empty argument to a one-parameter macro.
%define F(x) 42
%define G() 7
db F(), F( ), G()
; CHECK-NEXT: db 42, 42, 7
