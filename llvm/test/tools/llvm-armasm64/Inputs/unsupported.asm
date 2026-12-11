        AREA    |.text|, CODE, READONLY, THUMB
        THUMB
        PRESERVE8
        ASSERT  1 = 2
        INFO    0, "just a note"
        INFO    1, "stop here"
        IF {TRUE}
        nop
