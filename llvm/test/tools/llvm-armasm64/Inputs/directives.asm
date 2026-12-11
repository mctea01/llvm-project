        AREA    |.text$mn|, CODE, READONLY
        EXPORT  |sym@odd|
        EXPORT  wk [WEAK]
        EXTERN  maybe [WEAK]
        MAP     0
fa      FIELD   8
fb      FIELD   4
        GBLS    S
S       SETS    "prefix"
ctx     RN      x19

        MACRO
        PICK    $v
        LCLA    t
t       SETA    $v * 2
        IF t > 10
        mov     x0, #t
        MEXIT
        ELIF t > 4
        mov     x1, #t
        ELSE
        mov     x2, #t
        ENDIF
        nop
        MEND

|sym@odd|
wk      ldr     x0, [ctx, #fb]
        PICK    6
        PICK    3
        PICK    1
$S._end b       maybe
        AREA    |.rdata|, DATA, READONLY
        DCW     1, 2
        DCDU    3
        DCI     0xd503201f
        FILL    8, 0xab
        DCB     ("abcdef" :LEFT: 2) :CC: ("xyz" :RIGHT: 1), 2
        AREA    |.text$mn|, CODE, READONLY
        ret
        COMMON  shared, 16
        END
