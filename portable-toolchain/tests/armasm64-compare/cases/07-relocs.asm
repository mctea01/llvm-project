; Relocations against imported and local symbols with addends, in code and
; data, and expressions on labels.
; ARGS:
        AREA    |.text|, CODE, READONLY
        EXPORT  r
        IMPORT  ext
r       PROC
        adrp    x0, ext
        add     x0, x0, ext
        adrp    x1, local
        add     x1, x1, local
        ldr     x2, [x1, local]
        bl      ext
        b       %F1
        nop
1       ret
        ENDP
        AREA    |.data|, DATA, READWRITE
local   DCQ     ext
        DCQ     ext + 8
        DCQ     r
        DCD     (after - local)
after   DCD     0
        END
