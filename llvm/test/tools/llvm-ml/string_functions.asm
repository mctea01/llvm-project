; RUN: llvm-ml64 -filetype=s %s /Fo - | FileCheck %s
; RUN: llvm-ml64 -filetype=s %s /Fo /dev/null 2>&1 | FileCheck %s --check-prefix=ECHO

.code

t1 textequ @SubStr(<abcdef>, 2, 3)
t2 textequ @SubStr(<abcdef>, 4)
t3 catstr <x>, <y>, t1
t4 substr <hello>, 2, 3
t5 textequ <q>, t4
t6 textequ @CatStr(<x>, t1, %3+4, raw)
n1 sizestr t3
n2 instr t3, <bc>
n3 instr 4, <abcabc>, <bc>
n4 = @SizeStr(<abc>) + @InStr(2, <abab>, <ab>)
n5 = @InStr(<abc>, <zz>)
n6 = @CatStr(1) + 2

string_test PROC
; CHECK-LABEL: string_test:
  mov eax, @SizeStr(t1)
; CHECK: mov eax, 3
  dd n1, n2, n3, n4, n5, n6
; CHECK: .long 5
; CHECK-NEXT: .long 3
; CHECK-NEXT: .long 5
; CHECK-NEXT: .long 6
; CHECK-NEXT: .long 0
; CHECK-NEXT: .long 3
  ret
string_test ENDP

% echo t1 t2 t3 t4 t5 t6
; ECHO: bcd def xybcd ell qell xbcd7raw

; Numeric results stay decimal under another radix.
.code
.radix 16
; CHECK-LABEL: radix_fn:
; CHECK-NEXT: mov eax, 10
; CHECK-NEXT: mov eax, 12
radix_fn:
  mov eax, @SizeStr(<abcdefghij>)
  mov eax, @InStr(1, <abcdefghijkl>, <l>)
.radix 10

end
