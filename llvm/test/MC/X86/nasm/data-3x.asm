; RUN: llvm-mc --nasm -triple x86_64-pc-linux-gnu -filetype=obj -o %t %s 2>&1 | FileCheck %s --allow-empty --check-prefix=WARN
; RUN: llvm-objdump -s -j .data %t | FileCheck %s
; RUN: env SOURCE_DATE_EPOCH=1000000000 llvm-mc --nasm -triple x86_64-pc-linux-gnu -filetype=obj --nasm-define=TIME -o %t2 %s
; RUN: llvm-objdump -s -j .data %t2 | FileCheck %s --check-prefix=TIME
; RUN: not llvm-mc --nasm -triple x86_64-pc-linux-gnu -filetype=obj --nasm-define=ERR -o /dev/null %s 2>&1 | FileCheck %s --check-prefix=ERR
; NASM 3 data features: 8-bit and bfloat16 floating point, the FLOAT
; directive, the UTF operators, the integer logarithm operators and the
; predefined macros of NASM 3.02. The .data bytes match NASM 3.02.

%ifdef TIME
; SOURCE_DATE_EPOCH fixes the date and time macros, in UTC.
section .data
db __?DATE?__, " ", __?TIME?__, " ", __?UTC_DATE?__, " ", __?UTC_TIME?__
dd __?DATE_NUM?__, __?TIME_NUM?__, __?POSIX_TIME?__
; TIME:      0000 32303031 2d30392d 30392030 313a3436  2001-09-09 01:46
; TIME-NEXT: 0010 3a343020 32303031 2d30392d 30392030  :40 2001-09-09 0
; TIME-NEXT: 0020 313a3436 3a34309d 57310130 39000000  1:46:40.W1.09...
; TIME-NEXT: 0030 ca9a3b                               ..;
%elifdef ERR
dq __?ilog2e?__(3)
; ERR: [[#@LINE-1]]:4: error: ilog2 argument is not a power of two
float sideways
; ERR: [[#@LINE-1]]:7: error: unknown 'float' directive: sideways
dw __?utf16?__(3)
; ERR: [[#@LINE-1]]:16: error: __utf16__ requires a string argument
dw __?utf16?__(`\xff`)
; ERR: [[#@LINE-1]]:16: error: invalid UTF-8 string
%else
section .data
; 8-bit floats: sign, 4-bit exponent with a bias of 7, 3-bit mantissa.
db -0.2, 1.5, 0.0
db __?float8?__(1.5)
dw __?bfloat16?__(-3.1415), __?bfloat16?__(1.0e-40)
dw __?float16?__(1.5)
; FLOAT sets the rounding mode and denormals-are-zero.
float up
dd 1.1, -1.1
float down
dd 1.1, -1.1
float zero
dd 1.1, -1.1
float near
dd 1.1
float daz
dd 1.0e-40
%defstr F1 __?FLOAT?__
db F1, 0
float nodaz
dd 1.0e-40
float daz
float up
dd 1e-45
%defstr F2 __?FLOAT_DAZ?__ __?FLOAT_ROUND?__
db F2, 0
float default
dd 1.1
%defstr F3 __?FLOAT?__
db F3, 0
; UTF-16 and UTF-32 strings and character constants.
dw __?utf16?__(`a€`)
dd __?utf32?__("ab"), 1
db __?utf16be?__("a")
dq __?utf16?__("abc")
dq __?utf16?__('ab'), __?utf32be?__('a')
; Integer logarithms of unsigned values.
dq __?ilog2e?__(64), __?ilog2f?__(65), __?ilog2c?__(65)
dq __?ilog2c?__(0), __?ilog2f?__(0), __?ilog2c?__(1)
dq __?ilog2c?__(-1), __?ilog2f?__(-1)
; Version and other predefined macros.
db __?NASM_VER?__
dd __?NASM_VERSION_ID?__
db __?NASM_MAJOR?__, __?NASM_MINOR?__, __?NASM_SUBMINOR?__, __?NASM_PATCHLEVEL?__
%ifdef __?FILE?__
%ifdef __?LINE?__
%ifdef __?POSIX_TIME?__
%ifdef __?UTC_DATE_NUM?__
db "defined"
%endif
%endif
%endif
%endif
; WARN-NOT: warning
; CHECK:      0000 a53c003c 49c00100 003ecdcc 8c3fcccc  .<.<I....>...?..
; CHECK-NEXT: 0010 8cbfcccc 8c3fcdcc 8cbfcccc 8c3fcccc  .....?.......?..
; CHECK-NEXT: 0020 8cbfcdcc 8c3f0000 00006461 7a2c6e65  .....?....daz,ne
; CHECK-NEXT: 0030 617200c2 16010000 00000064 617a2075  ar.........daz u
; CHECK-NEXT: 0040 7000cdcc 8c3f6e6f 64617a2c 6e656172  p....?nodaz,near
; CHECK-NEXT: 0050 006100ac 20610000 00620000 00010000  .a.. a...b......
; CHECK-NEXT: 0060 00006161 00620063 00000061 00620000  ..aa.b.c...a.b..
; CHECK-NEXT: 0070 00000000 00006100 00000006 00000000  ......a.........
; CHECK-NEXT: 0080 00000006 00000000 00000007 00000000  ................
; CHECK-NEXT: 0090 00000000 00000000 00000000 00000000  ................
; CHECK-NEXT: 00a0 00000000 00000000 00000040 00000000  ...........@....
; CHECK-NEXT: 00b0 0000003f 00000000 00000033 2e303200  ...?.......3.02.
; CHECK-NEXT: 00c0 00020303 02000064 6566696e 6564      .......defined
%endif
