        GET     unwind.inc
        AREA    |.text|, CODE, READONLY
        nop
        RELOC   2
        DCD     0
        RELOC   5
        DCB     1
        RELOC   2
        CheckName "TEST", lr
        DCD     :RCONST:q0
        AREA    |.x|oops, CODE
        END
