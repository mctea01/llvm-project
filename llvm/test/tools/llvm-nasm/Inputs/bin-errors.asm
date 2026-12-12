%ifdef OVERLAP
section a start=0x10
db 1,2,3,4
section b start=0x12
db 5
%endif
%ifdef UNKNOWN
section x follows=nonexist
db 1
%endif
%ifdef ORIGIN
org 0x100
section .text start=0x50
nop
%endif
%ifdef EXTERN
extern bar
call bar
%endif
%ifdef UNDEF
call foo
%endif
%ifdef COMMON
common c 4
%endif
%ifdef REORG
org 0x100
org 0x200
%endif
%ifdef ATTR
section .text align=3
section .data align=16 start=0x3
db 1
section z progbits
section z nobits
section q start=5 follows=z
section r bogus=1
%endif
%ifdef CYCLE
section a follows=b
db 1
section b follows=a
db 2
%endif
