; A literal pool load of an EQU constant defined further down.
; EXPECT: fail
        AREA    |.text|, CODE, READONLY
        ldr     x2, =OFF
        ret
OFF     EQU     16
        END
