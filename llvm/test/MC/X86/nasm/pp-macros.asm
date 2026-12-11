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

; %substr starts below 1 count as 1; %ifnum rejects floating-point constants.
%substr X 'abcdef', 0, 3
db X
%substr Y 'abcdef', -1, 3
db Y
%substr Z 'abcdef', 0
db Z
%substr W 'abcdef', 2, -2
db W
%define V 1.0
%ifnum V
db 1
%endif
%ifnum 1e3
db 2
%endif
%ifnum 0x10
db 3
%endif
%ifnum 1.5e
db 4
%endif
; CHECK-NEXT: db 'abc'
; CHECK-NEXT: db 'abc'
; CHECK-NEXT: db 'a'
; CHECK-NEXT: db 'bcde'
; CHECK-NEXT: db 3

; %xdefine expands its body at definition time, but not its parameters.
%define xp 10
%xdefine XF(xp) xp
db XF(2)
%define yv 5
%xdefine XG(a) a+yv
%define yv 6
db XG(1)
%define XADD(p,q) (p)+(q)
%xdefine XH(a) XADD(a, yv)
db XH(1)
%xdefine XK(a) a %+ 1
db XK(xp)
; CHECK-NEXT: db 2
; CHECK-NEXT: db 1+5
; CHECK-NEXT: db (1)+(6)
; CHECK-NEXT: db a1

; A function-like expansion that ends in a macro name is rescanned together
; with the argument list that follows it.
%define FN(x) x
%define PICK(x) x
db PICK(FN)(2)
; CHECK-NEXT: db 2
