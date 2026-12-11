; -sourcelink with -g. Microsoft armasm64 writes the file into .debug$S;
; llvm-armasm64 only checks it so far, so a CodeView difference is expected.
; ARGS: -g -sourcelink:{dir}/06-sourcelink.json
        AREA    |.text|, CODE, READONLY
        EXPORT  sl
sl      PROC
        mov     x0, #1
        ret
        ENDP
        END
