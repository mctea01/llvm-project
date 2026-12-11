; The line numbers in the names of local label records (-g). Each label
; follows one kind of line: lines of a GET file, lines skipped by IF, lines
; of a macro whose IF skips some, and a WHILE loop in a macro.
; ARGS: -g -i {dir}/inc
        GET     defs.inc
        AREA    |.text|, CODE, READONLY
        MACRO
        PICK    $v
        IF $v > 1
        nop
        ELSE
        nop
        nop
        ENDIF
        MEND
        MACRO
        NOPS    $n
        LCLA    i
i       SETA    $n
        WHILE   i > 0
        nop
i       SETA    i - 1
        WEND
        MEND
        EXPORT  f
f       PROC
1       nop
        IF {FALSE}
        nop
        nop
        nop
        ENDIF
2       nop
        PICK    2
3       nop
        NOPS    3
4       nop
        ENDP
        END
