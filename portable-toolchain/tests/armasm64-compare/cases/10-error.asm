; Both assemblers must reject an unknown instruction.
; EXPECT: fail
        AREA    |.text|, CODE, READONLY
        frobnicate x0, x1
        END
