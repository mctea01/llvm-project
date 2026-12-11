        AREA    |.text|, CODE, READONLY
        add     x0, x1, #OFF
        ldr     x0, [x1, #OFF]
        ldr     x2, =OFF
OFF     EQU     16
        END
