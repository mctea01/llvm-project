        AREA    |.text|, CODE, READONLY
        IMPORT  known
        EXTERN  maybe
        EXPORT  missing
        EXPORT  f
f       PROC
        bl      known
        bl      maybe
        bl      typo
        adrp    x0, table
        ret
        ENDP
        AREA    |.rdata|, DATA, READONLY
        DCQ     typo, f
        END
