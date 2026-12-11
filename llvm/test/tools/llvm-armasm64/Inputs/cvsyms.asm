; CodeView symbol records written with -g.
        AREA    |.text|, CODE, READONLY
        MACRO
        TWO
        nop
        nop
        MEND
loc     PROC
        TWO
1       b       %B1
        ret
        ENDP
        AREA    |.data|, DATA
w       DCW     1
d       DCD     2
q       DCQ     3
s       DCFS    1.0
b       DCB     4
z       SPACE   4
        AREA    |.pdata|, DATA
pd      DCD     loc
        END
