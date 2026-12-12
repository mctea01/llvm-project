; RUN: not llvm-mc --nasm -triple x86_64-pc-linux-gnu --nasm-preprocess-only %s -o /dev/null 2>&1 | FileCheck %s
; Errors and warnings from multi-line macros and the context stack, as nasm
; 3.02 reports them.

%macro pp 2
db %1
%endmacro
pp 1
%macro ov 1
db 1
%endmacro
%macro ov 1
db 2
%endmacro
%rmacro rr 0
nop
%endmacro
%macro ccx 1
db %-1
%endmacro
ccx foo
%endmacro
%exitmacro
%rotate 1
%$a: nop
%pop
%push x
%pop y
%stacksize bogus
%arg r:foo
%arg s
%macro unterminated 0

; CHECK: :8:1: warning: multi-line macro `pp' exists, but not taking 1 parameter
; CHECK: :12:1: warning: redefining multi-line macro `ov'
; CHECK: :15:1: warning: reserved directive `%rmacro', treating as '%macro'
; CHECK: :19:1: error: macro parameter `%-1' is not a condition code
; CHECK: :21:1: note: while expanding macro `ccx' called here
; CHECK: :22:1: error: `%endmacro': not defining a macro
; CHECK: :23:1: error: `%exitmacro' not within `%macro' block
; CHECK: :24:1: error: `%rotate' invoked outside a macro call
; CHECK: :25:1: error: `%$a': context stack is empty
; CHECK: :26:1: error: `%pop': context stack is empty
; CHECK: :28:1: error: `%pop' in wrong context: x, expected y
; CHECK: :29:1: error: `%stacksize' invalid size type
; CHECK: :30:1: error: invalid size type for `%arg' missing directive
; CHECK: :31:1: error: syntax error processing `%arg' directive
; CHECK: :32:1: error: end of input while still defining macro `unterminated'
