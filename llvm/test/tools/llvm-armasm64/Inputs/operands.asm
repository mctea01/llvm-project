; Operands that are registers, not symbols, and EQU constants.
        AREA    |.text|, CODE, READONLY
myreg   RN      x5
OFF     EQU     16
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
        END
