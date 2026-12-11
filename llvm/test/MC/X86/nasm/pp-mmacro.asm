; RUN: llvm-mc --nasm -triple x86_64-pc-linux-gnu --nasm-preprocess-only %s | FileCheck %s
; Multi-line macros: parameters, defaults, greedy and variadic parameters,
; local labels, %00, condition-code parameters, %rotate, ranges, overloading,
; nested definitions and %exitmacro. The output matches nasm 3.02 -E.

%macro outer 1
%macro inner 1
db %1, %0
%endmacro
inner 5
%rep 2
db %1
%endrep
%endmacro
outer 3

; A macro does not call itself; %rmacro is treated as %macro.
%macro rec 1
%if %1 > 0
db %1
rec %1-1
%endif
%endmacro
rec 2

%macro lab 0-1 7
%00: db %1, %0
%%x: jmp %%x
%endmacro
foo: lab
bar lab 4
lab

%macro cc 1
j%+1 x
j%-1 x
%endmacro
cc z
cc ae

%macro nm 0
db %?, %??
%endmacro
%imacro im 0
db %?, %??
%endmacro
nm
IM

%macro gr 1-*
db %0
%rotate 1
db %1, %{1:-1}
%endmacro
gr 1,2,{3,4}

%macro ov 1
db 1, %1
%endmacro
%macro ov 2
db 2, %1, %2
%endmacro
ov 5
ov 5, 6

%macro df 1-3 10, 20
db %0, %1, %2, %3
%endmacro
df 1
df 1, 2
df 1, , 3

%macro gd 1+
db %1
%endmacro
gd 1, 2, 3

%macro ex 1
%if %1
%exitmacro
%endif
db %1
%endmacro
ex 0
ex 1

%macro e2 1
%rep 3
db %1
%exitmacro
%endrep
db 5
%endmacro
e2 9

%macro sel 1-*
db %{2:3}, %{3:2}, %{-1:1}
db %1%+_x, %{1}0
%endmacro
sel 1,2,3,4

%ifmacro sel
db 99
%endif
%ifmacro sel 2
db 98
%endif
%ifmacro sel 0
db 97
%endif
%unmacro sel 1-*
%ifmacro sel
db 96
%endif

; Braces group an argument; parentheses do not.
%macro pp 1
db %1
%endmacro
pp {1, 2}
pp ''

; Single-line macros expand before the macro name is looked up.
%macro one 1
db %1
%endmacro
%define X one
%define Y 7
X 4
one Y
lbl: X 5

; %ifidn compares the text before and after the first comma.
%ifidn a,a,b
db 50
%else
db 51
%endif

; CHECK: db 5, 1
; CHECK-NEXT: db 3
; CHECK-NEXT: db 3
; CHECK-NEXT: db 2
; CHECK-NEXT: rec 2-1
; CHECK-NEXT: foo: db 7, 1
; CHECK-NEXT: ..@3.x: jmp ..@3.x
; CHECK-NEXT: bar: db 4, 1
; CHECK-NEXT: ..@4.x: jmp ..@4.x
; CHECK-NEXT: : db 7, 1
; CHECK-NEXT: ..@5.x: jmp ..@5.x
; CHECK-NEXT: jz x
; CHECK-NEXT: jnz x
; CHECK-NEXT: jae x
; CHECK-NEXT: jnae x
; CHECK-NEXT: db nm, nm
; CHECK-NEXT: db IM, im
; CHECK-NEXT: db 3
; CHECK-NEXT: db 2, 2,3,4,1
; CHECK-NEXT: db 1, 5
; CHECK-NEXT: db 2, 5, 6
; CHECK-NEXT: db 3, 1, 10, 20
; CHECK-NEXT: db 3, 1, 2, 20
; CHECK-NEXT: db 3, 1, , 3
; CHECK-NEXT: db 1, 2, 3
; CHECK-NEXT: db 0
; CHECK-NEXT: db 9
; CHECK-NEXT: db 2,3, 3,2, 4,3,2,1
; CHECK-NEXT: db 1_x, 10
; CHECK-NEXT: db 99
; CHECK-NEXT: db 98
; CHECK-NEXT: db 1, 2
; CHECK-NEXT: db ''
; CHECK-NEXT: db 4
; CHECK-NEXT: db 7
; CHECK-NEXT: lbl:
; CHECK-NEXT: db 5
; CHECK-NEXT: db 51
