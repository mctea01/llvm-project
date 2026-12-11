; Uses the unwind macros the way code using the Windows SDK headers does.
        GET     unwind.inc

        IMPORT  Callee

        FUNC_ENTRY First
        SAVE_FP_LR 32
        bl      Callee
        RESTORE_FP_LR_RETURN 32
        FUNC_END

        FUNC_ENTRY Second, comdat
        SAVE_FP_LR 16
        bl      Callee
        RESTORE_FP_LR_RETURN 16
        FUNC_END

        AREA    |.rdata|, DATA, READONLY
Table
        DCD     First
        RELOC   2
        DCD     Table
        RELOC   8
        DCW     Table
        RELOC   0xD

        ; ALIGN with an offset: the word ends on a 16 byte boundary.
        AREA    |.text|, CODE, READONLY
        ASSERT(LabelIndex == 6)
        DCB     1
        ALIGN   16, 12
Word    DCD     0
Third
        adrp    x16, Table
        ldr     x16, [x16, Table]
        add     x17, x16, Table
        ret
        END
