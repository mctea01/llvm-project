; GET with -i, a weak import with an imported fallback, and a macro from
; the included file.
; ARGS: -i {dir}/inc
; ARGS: -g -i {dir}/inc
; ARGS: -i {dir}/inc -predefine "FLAG SETA 7"
        GET     defs.inc
        AREA    |.text|, CODE, READONLY
        IMPORT  fallback
        IMPORT  weakfn, WEAK fallback
        EXPORT  f
f       PROC
        mov     x0, #VAL
        IF :DEF:FLAG
        mov     x1, #FLAG
        ENDIF
        bl      weakfn
        RET2
        ENDP
        END
