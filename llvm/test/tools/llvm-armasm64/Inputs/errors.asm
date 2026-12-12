        AREA    |.text|, CODE, READONLY
        nop
        bogus   x0
        b       %F7
        MACRO
        BIG
        mov     x0, #99999999
        MEND
        BIG
        END
