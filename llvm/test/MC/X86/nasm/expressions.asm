; RUN: llvm-mc --nasm -triple x86_64-pc-linux-gnu -filetype=obj -o %t %s
; RUN: llvm-objdump -s -j .data %t | FileCheck %s
; Operators on values known only after layout. Matches NASM 2.16.01.

section .data
st: dd ($-$$) ^^ 1
dd ($-$$) ^^ 0
dq ($-$$-12) / 2
dq ($-$$-20) % 7
dq ($-$$) / 3
dq ($-$$-40) // 2
dq ($-$$-48) %% 5
dd ($-$$) && 1, ($-$$) || 0

; CHECK:      Contents of section .data:
; CHECK-NEXT:  0000 01000000 01000000 feffffff ffffff7f  ................
; CHECK-NEXT:  0010 05000000 00000000 08000000 00000000  ................
; CHECK-NEXT:  0020 fcffffff ffffffff fdffffff ffffffff  ................
; CHECK-NEXT:  0030 01000000 01000000                    ........
