; Both assemblers must reject an EQU constant used before its definition.
; EXPECT: fail
        AREA    |.text|, CODE, READONLY
        add     x0, x1, #OFF
OFF     EQU     16
        END
