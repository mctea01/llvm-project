; An ARM64EC entry thunk and function from the Windows SDK headers.
; PREPROCESS
; ARGS: -machine ARM64EC
; ARGS: -g -machine ARM64EC
#include "kxarm64.h"
        TEXTAREA
        ARM64EC_ENTRY_THUNK A64NAME(EcFunc), 2, 4
        NESTED_ENTRY A64NAME(EcFunc)
        PROLOG_SAVE_REG_PAIR    fp, lr, #-16!
        EPILOG_RESTORE_REG_PAIR fp, lr, #16!
        EPILOG_RETURN
        NESTED_END A64NAME(EcFunc)
        END
