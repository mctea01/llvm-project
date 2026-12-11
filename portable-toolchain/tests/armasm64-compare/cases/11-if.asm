; IF, ELSE and ENDIF outside a macro.
; ARGS:
; ARGS: -g
        AREA    |.text|, CODE, READONLY
        GBLA    Count
Count   SETA    3
f       PROC
        IF Count > 2
        mov     x2, #Count
        ELSE
        mov     x2, #0
        ENDIF
        IF Count > 5
        mov     x3, #1
        ELSE
        mov     x3, #2
        ENDIF
        ret
        ENDP
        END
