; Operands that are registers, not symbols, and EQU constants used before
; their definition.
        AREA    |.text|, CODE, READONLY
myreg   RN      x5
f       PROC
        add     v0.4s, v1.4s, v2.4s
        add     v4.2d, v5.2d, v6.2d
        adds    x0, x1, x2
        add     x0, x1, myreg
        ldr     x0, [x1, myreg]
        add     x0, x1, #OFF
        ldr     x0, [x1, #OFF]
        ret
        ENDP
OFF     EQU     16
        END
