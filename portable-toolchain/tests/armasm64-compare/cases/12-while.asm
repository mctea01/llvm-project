; WHILE and WEND outside a macro, with no spaces around the operators.
; ARGS:
; ARGS: -g
        AREA    |.text|, CODE, READONLY
        GBLA    Count
Count   SETA    3
f       PROC
        WHILE Count>0
        nop
Count   SETA    Count-1
        WEND
        ret
        ENDP
        END
