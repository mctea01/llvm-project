; WHILE and WEND with no PROC around them, and a SETA with spaces.
; ARGS:
        AREA    |.text|, CODE, READONLY
        GBLA    Count
Count   SETA    2
        WHILE   Count > 0
        nop
Count   SETA    Count - 1
        WEND
        ret
        END
