; Functions, data, macros, variables and local labels. Conditionals and
; loops are in 11-if.asm and 12-while-macro.asm.
; ARGS:
; ARGS: -g
; ARGS: -g -gh:SHA1
; ARGS: -list {lst}
        AREA    |.text|, CODE, READONLY, ALIGN=3
        EXPORT  add2
        IMPORT  helper

        GBLA    Count
Count   SETA    3

        MACRO
$lab    ADDN    $reg, $n
$lab    add     $reg, $reg, #$n
        MEND

add2    PROC
        ADDN    x0, 2
again   ADDN    x1, 1
        mov     x2, #Count
1       subs    x3, x3, #1
        b.ne    %B1
        cbz     x3, %F2
        bl      helper
2       mov     x4, #&ff
        mov     w5, #2_101
        mov     w6, #'A'
        mov     w7, #(1 :SHL: 4) :OR: 3
        b       again
        ret
        ENDP

        AREA    |.rdata|, DATA, READONLY
tbl     DCD     1, 2
        DCQ     add2
str     DCB     "hi""x", 0
        ALIGN   8
q       DCQ     0x1122334455667788
        AREA    |.bss|, NOINIT, READWRITE
buf     SPACE   16
        END
