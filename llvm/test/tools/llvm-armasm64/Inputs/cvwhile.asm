; Line numbers in local label records after a WHILE loop and a GET file.
        GET     defs.inc
        AREA    |.text|, CODE, READONLY
        MACRO
        NOPS    $n
        LCLA    i
i       SETA    $n
        WHILE   i > 0
        nop
i       SETA    i - 1
        WEND
        MEND
f       PROC
        NOPS    3
1       ret
        ENDP
        END
