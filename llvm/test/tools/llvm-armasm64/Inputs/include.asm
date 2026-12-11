        GET     defs.inc
        AREA    |.text|, CODE, READONLY
        IMPORT  weakfn, WEAK fallback
        EXPORT  f
f       PROC
        mov     x0, #VAL
        IF :DEF:FLAG
        mov     x1, #FLAG
        ENDIF
        bl      weakfn
        RET2
        ENDP
        IMPORT  fallback
        ret
        END
