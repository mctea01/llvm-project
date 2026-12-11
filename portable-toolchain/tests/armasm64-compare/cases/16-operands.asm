; SIMD registers with an arrangement in the third operand of ADD, and EQU
; constants that an operand uses before their definition.
; ARGS: -g
        AREA    |.text|, CODE, READONLY
        EXPORT  f
f       PROC
        add     v0.4s, v1.4s, v2.4s
        add     v4.2d, v5.2d, v6.2d
        ld1     {v0.16b}, [x0]
        add     x0, x1, #OFF
        ldr     x0, [x1, #OFF]
        mov     x2, #SIZE
        ret
        ENDP
OFF     EQU     16
SIZE    EQU     OFF * 4
        END
