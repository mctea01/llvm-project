; Object details that follow Microsoft armasm64.
        AREA    |.text|, CODE, READONLY
        EXPORT  Proc1
        EXPORT  Alt
Proc1   PROC
        bl      Alt
        mov     x0, x0
Alt
        ALIGN   16
        DCD     (Proc1 - ({PC} + 4)) + 1
        ret
        ENDP
        EXPORT  Out
Out     ret
        AREA    |.data|, DATA
        DCD     Proc1 - {PC}
        END
