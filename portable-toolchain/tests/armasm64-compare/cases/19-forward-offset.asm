; A load offset without '#' that uses an EQU constant defined further down.
; EXPECT: fail
        AREA    |.text|, CODE, READONLY
        ldr     x0, [x1, OFF]
        ret
OFF     EQU     16
        END
