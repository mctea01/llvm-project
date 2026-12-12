; -sourcelink with -g: an S_SOURCELINK record in .debug$S that points to
; an LF_STRING_ID type in .debug$T with the file's text.
; ARGS: -g -sourcelink:{dir}/06-sourcelink.json
        AREA    |.text|, CODE, READONLY
        EXPORT  sl
sl      PROC
        mov     x0, #1
        ret
        ENDP
        END
