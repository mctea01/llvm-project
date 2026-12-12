; The same code built for ARM64EC.
; ARGS: -machine ARM64EC
; ARGS: -g -machine ARM64EC
        AREA    |.text|, CODE, READONLY
        EXPORT  |#EcFunc|
        IMPORT  |#Helper|
|#EcFunc| PROC
        stp     fp, lr, [sp, #-16]!
        bl      |#Helper|
        ldp     fp, lr, [sp], #16
        ret
        ENDP
        AREA    |.rdata|, DATA, READONLY
        DCQ     |#EcFunc|
        END
