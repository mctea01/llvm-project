; Which GET files the checksum table lists (-g): one with only an EQU that is
; used, one whose macro is expanded and one whose macro is never expanded.
; ARGS: -g -i {dir}/inc
        GET     equonly.inc
        GET     macused.inc
        GET     macunused.inc
        AREA    |.text|, CODE, READONLY
        EXPORT  f
f       PROC
        mov     x0, #SIX
        TWO
        ret
        ENDP
        END
