; WHILE and WEND inside a macro, written as in Arm's armasm documentation.
; ARGS:
; ARGS: -g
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
        EXPORT  f
f       PROC
        NOPS    3
        ret
        ENDP
        END
