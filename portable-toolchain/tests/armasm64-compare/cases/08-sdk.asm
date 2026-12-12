; NESTED_ENTRY, prologs and epilogs, a handler, COMDAT and leaf functions
; from the Windows SDK headers. The headers are not part of this repository;
; the script finds them in the installed Windows SDK.
; PREPROCESS
; ARGS:
; ARGS: -g
#include "kxarm64.h"

        TEXTAREA

        IMPORT  Helper
        IMPORT  MyHandler
        EXPORT  GlobalData

        NESTED_ENTRY Func1
        PROLOG_SAVE_REG_PAIR    fp, lr, #-80!
        PROLOG_SAVE_REG_PAIR    x19, x20, #16
        PROLOG_SAVE_NEXT_PAIR   stp x21, x22, [sp, #32]
        PROLOG_SAVE_REG         d8, #48
        PROLOG_STACK_ALLOC      0x40
        PROLOG_NOP              mov x9, x0
        bl      Helper
        EPILOG_STACK_FREE       0x40
        EPILOG_RESTORE_REG      d8, #48
        EPILOG_RESTORE_NEXT_PAIR ldp x21, x22, [sp, #32]
        EPILOG_RESTORE_REG_PAIR x19, x20, #16
        EPILOG_RESTORE_REG_PAIR fp, lr, #80!
        EPILOG_RETURN
        NESTED_END Func1

        NESTED_ENTRY Func2,,MyHandler
        PROLOG_SAVE_REG_PAIR    fp, lr, #-16!
        bl      Helper
        EPILOG_RESTORE_REG_PAIR fp, lr, #16!
        EPILOG_RETURN
        NESTED_END Func2

        NESTED_ENTRY_COMDAT Func3
        PROLOG_SAVE_REG_PAIR_NO_FP fp, lr, #-16!
        bl      Helper
        EPILOG_RESTORE_REG_PAIR fp, lr, #16!
        EPILOG_RETURN
        NESTED_END Func3

        LEAF_ENTRY Leaf1
        ALTERNATE_ENTRY Leaf1Alt
        mov     x0, #1
        ret
        LEAF_END Leaf1

        DATAAREA
GlobalData
        DCQ     Func1
        DCD     0x12345678

        END
