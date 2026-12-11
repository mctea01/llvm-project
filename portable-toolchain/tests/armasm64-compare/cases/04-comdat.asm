; COMDAT code with an associative .pdata, as in hand-written unwind data.
; ARGS:
; ARGS: -g
        AREA    |.text|, CODE, READONLY
        EXPORT  Plain
Plain   PROC
        ret
        ENDP

        AREA    |.text$mn|{|Foo|}, CODE, READONLY, ALIGN=2
        EXPORT  Foo
Foo     PROC
        stp     fp, lr, [sp, #-16]!
        mov     fp, sp
        ldp     fp, lr, [sp], #16
        ret
        ENDP

        AREA    |.pdata|{|Foo_pdata|}, DATA, READONLY, ALIGN=2, ASSOC=|.text$mn|{|Foo|}
Foo_pdata
        DCD     Foo
        RELOC   2
        DCD     0x00410005
        END
