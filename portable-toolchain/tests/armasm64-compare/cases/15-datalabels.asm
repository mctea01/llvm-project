; CodeView records of data labels (-g): the type comes from the directive
; on the label's line. Also tells whether armasm64 leaves out the record of
; a label that is its own area's COMDAT key, or of any label in |.pdata|.
; ARGS: -g
        AREA    |.text|, CODE, READONLY
        EXPORT  f
f       PROC
        ret
        ENDP
        AREA    |.rdata|{|Key1|}, DATA, READONLY
Key1    DCD     1
other   DCD     2
        AREA    |.pdata|, DATA, READONLY
pd      DCD     f
        AREA    |.data|, DATA, READWRITE
w       DCW     1
dd      DCDU    4
dq      DCQU    3
fs      DCFS    1.5
fd      DCFD    2.5
fl      FILL    4, 0
alone
        DCD     5
        EXPORT  pub
pub     DCB     1
        END
