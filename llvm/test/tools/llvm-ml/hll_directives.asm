; RUN: llvm-ml64 -filetype=s %s /Fo - | FileCheck %s

.data
sv sdword -1
uv dword 1
sbyte_count dword 0

.code

if_test PROC
; CHECK-LABEL: if_test:
  .if eax == 1 && ebx != 2 || ecx
    nop
  .elseif sv < 0
    int 3
  .elseif uv < 0
    int 1
  .else
    ret
  .endif
; CHECK:      cmp eax, 1
; CHECK-NEXT: jne [[OR:@C[0-9A-F]+]]
; CHECK-NEXT: cmp ebx, 2
; CHECK-NEXT: jne [[BODY:@C[0-9A-F]+]]
; CHECK-NEXT: [[OR]]:
; CHECK-NEXT: cmp ecx, 0
; CHECK-NEXT: je [[ELSEIF1:@C[0-9A-F]+]]
; CHECK-NEXT: [[BODY]]:
; CHECK-NEXT: nop
; CHECK-NEXT: jmp [[EXIT:@C[0-9A-F]+]]
; CHECK-NEXT: [[ELSEIF1]]:
; CHECK-NEXT: cmp dword ptr [rip + sv], 0
; CHECK-NEXT: jge [[ELSEIF2:@C[0-9A-F]+]]
; CHECK-NEXT: int3
; CHECK-NEXT: jmp [[EXIT]]
; CHECK-NEXT: [[ELSEIF2]]:
; CHECK-NEXT: cmp dword ptr [rip + uv], 0
; CHECK-NEXT: jae [[ELSE:@C[0-9A-F]+]]
; CHECK-NEXT: int 1
; CHECK-NEXT: jmp [[EXIT]]
; CHECK-NEXT: [[ELSE]]:
; CHECK-NEXT: ret
; CHECK-NEXT: [[EXIT]]:

  .if 5 < eax
    nop
  .endif
; CHECK:      cmp eax, 5
; CHECK-NEXT: jbe [[END:@C[0-9A-F]+]]
; CHECK-NEXT: nop
; CHECK:      [[END]]:

  .if sdword ptr [rcx] >= ebx
    nop
  .endif
; CHECK:      cmp dword ptr [rcx], ebx
; CHECK-NEXT: jl

  .if CARRY? || !(al & 1)
    nop
  .endif
; CHECK:      jb [[BODY2:@C[0-9A-F]+]]
; CHECK-NEXT: test al, 1
; CHECK-NEXT: jne {{@C[0-9A-F]+}}
; CHECK-NEXT: [[BODY2]]:
  ret
if_test ENDP

loop_test PROC
; CHECK-LABEL: loop_test:
  .while ecx > 0
    dec ecx
    .break .if ZERO?
    .continue .if eax & 1
  .endw
; CHECK:      jmp [[TEST:@C[0-9A-F]+]]
; CHECK-NEXT: [[TOP:@C[0-9A-F]+]]:
; CHECK-NEXT: dec ecx
; CHECK-NEXT: je [[EXIT:@C[0-9A-F]+]]
; CHECK-NEXT: test eax, 1
; CHECK-NEXT: jne [[TEST]]
; CHECK-NEXT: [[TEST]]:
; CHECK-NEXT: cmp ecx, 0
; CHECK-NEXT: ja [[TOP]]
; CHECK-NEXT: [[EXIT]]:

  .repeat
    inc eax
  .until eax >= 10
; CHECK:      [[TOP2:@C[0-9A-F]+]]:
; CHECK-NEXT: inc eax
; CHECK-NEXT: {{@C[0-9A-F]+}}:
; CHECK-NEXT: cmp eax, 10
; CHECK-NEXT: jb [[TOP2]]
; CHECK-NEXT: {{@C[0-9A-F]+}}:

  .repeat
    nop
  .untilcxz
; CHECK:      [[TOP3:@C[0-9A-F]+]]:
; CHECK-NEXT: nop
; CHECK-NEXT: {{@C[0-9A-F]+}}:
; CHECK-NEXT: loop [[TOP3]]
; CHECK-NEXT: {{@C[0-9A-F]+}}:

  .repeat
    nop
  .untilcxz al == 5
; CHECK:      [[TOP4:@C[0-9A-F]+]]:
; CHECK-NEXT: nop
; CHECK-NEXT: {{@C[0-9A-F]+}}:
; CHECK-NEXT: cmp al, 5
; CHECK-NEXT: loopne [[TOP4]]
; CHECK-NEXT: {{@C[0-9A-F]+}}:

  .while 1
    .break
  .endw
; CHECK:      jmp [[TEST5:@C[0-9A-F]+]]
; CHECK-NEXT: [[TOP5:@C[0-9A-F]+]]:
; CHECK-NEXT: jmp [[EXIT5:@C[0-9A-F]+]]
; CHECK-NEXT: [[TEST5]]:
; CHECK-NEXT: jmp [[TOP5]]
; CHECK-NEXT: [[EXIT5]]:
  ret
loop_test ENDP

; HLL directives work inside macros.
cmax MACRO reg, lim
  .if reg > lim
    mov reg, lim
  .endif
ENDM

macro_test PROC
; CHECK-LABEL: macro_test:
  cmax eax, 100
; CHECK:      cmp eax, 100
; CHECK-NEXT: jbe [[END6:@C[0-9A-F]+]]
; CHECK-NEXT: mov eax, 100
; CHECK-NEXT: [[END6]]:
  ret
macro_test ENDP

; Brackets must not hide a signed symbol, and names that merely start with
; a signed type keep their spelling.
names_test PROC
; CHECK-LABEL: names_test:
  .if [sv] < 0
    nop
  .endif
; CHECK:      cmp dword ptr [rip + sv], 0
; CHECK-NEXT: jge [[END7:@C[0-9A-F]+]]
; CHECK-NEXT: nop
; CHECK-NEXT: [[END7]]:
  .if sbyte_count == 0
    nop
  .endif
; CHECK:      cmp dword ptr [rip + sbyte_count], 0
; CHECK-NEXT: jne [[END8:@C[0-9A-F]+]]
  ret
names_test ENDP

; An explicit PTR cast decides signedness, and a signed cast in a
; single-operand condition is reduced to plain size.
cast_test PROC
; CHECK-LABEL: cast_test:
  .if dword ptr [sv] < 0
    nop
  .endif
; CHECK:      cmp dword ptr [rip + sv], 0
; CHECK-NEXT: jae
  .if sdword ptr [rax]
    nop
  .endif
; CHECK:      cmp dword ptr [rax], 0
; CHECK-NEXT: je
  ret
cast_test ENDP

; Structure fields and TYPEDEF names keep their declared signedness.
SPT struct
  ux dword ?
  sx sdword ?
SPT ends
myint typedef sdword
.data
pt SPT <>
ti myint -1
.code
field_test PROC
; CHECK-LABEL: field_test:
  .if pt.sx < 0
    nop
  .endif
; CHECK:      cmp dword ptr [rip + pt+4], 0
; CHECK-NEXT: jge
  .if pt.ux < 0
    nop
  .endif
; CHECK:      cmp dword ptr [rip + pt], 0
; CHECK-NEXT: jae
  .if [rax].SPT.sx < 0
    nop
  .endif
; CHECK:      cmp dword ptr [rax + 4], 0
; CHECK-NEXT: jge
  .if ti < 0
    nop
  .endif
; CHECK:      cmp dword ptr [rip + ti], 0
; CHECK-NEXT: jge
  ret
field_test ENDP

; .untilcxz operands are normalized like other comparisons.
untilcxz_test PROC
; CHECK-LABEL: untilcxz_test:
  .repeat
    nop
  .untilcxz 5 == eax
; CHECK:      cmp eax, 5
; CHECK-NEXT: loopne
  .repeat
    nop
  .untilcxz sdword ptr [rax] == 0
; CHECK:      cmp dword ptr [rax], 0
; CHECK-NEXT: loopne
  .repeat
    nop
  .untilcxz 1 == 1
; CHECK:      loop [[EXIT:@C[0-9A-F]+]]
; CHECK-NEXT: [[EXIT]]:
  ret
untilcxz_test ENDP

; A text macro as the leading operand of a condition.
reg_tm textequ <eax>
; CHECK-LABEL: textmacro_test:
; CHECK: cmp eax, 1
; CHECK-NEXT: jne
textmacro_test PROC
  .if reg_tm == 1
    nop
  .endif
  ret
textmacro_test ENDP

; Under .radix 16, 0A is a nonzero constant: the body is always executed.
.radix 16
; CHECK-LABEL: radix_test:
; CHECK-NOT: jmp
; CHECK: int3
radix_test PROC
  .if 0A
    int3
  .endif
  ret
radix_test ENDP
.radix 10

; Constant expressions and named constants in conditions.
LIMIT_C EQU 5
ALWAYS_C EQU 1
NEVER_C EQU 0
; CHECK-LABEL: const_test:
; CHECK: cmp eax, -1
; CHECK-NEXT: jne
; CHECK: cmp eax, 5
; CHECK-NEXT: jbe
; CHECK: cmp eax, 6
; CHECK-NEXT: jne
; CHECK: jmp [[NEVER:@C[0-9A-F]+]]
; CHECK-NEXT: int3
; CHECK-NEXT: [[NEVER]]:
const_test PROC
  .if -1 == eax
    nop
  .endif
  .if LIMIT_C < eax
    nop
  .endif
  .if eax == LIMIT_C + 1
    nop
  .endif
  .if NEVER_C
    int3
  .endif
  .while ALWAYS_C
    .break
  .endw
  ret
const_test ENDP

; Variables are case-insensitive; TEST puts the immediate on the right;
; a .while test uses the radix in effect at the .while.
; CHECK-LABEL: misc_test:
; CHECK: cmp eax, 5
; CHECK: test eax, 1
; CHECK: jmp [[SKIP:@C[0-9A-F]+]]
; CHECK-NEXT: int3
; CHECK-NEXT: [[SKIP]]:
; CHECK: cmp dword ptr [rbx + 10], 10
; CHECK: mov eax, 16
misc_test PROC
  .if limit_c < eax
    nop
  .endif
  .if 1 & eax
    nop
  .endif
  .if 3 & 4
    int3
  .endif
  .while dword ptr [rbx+10] < 10
.radix 16
    inc eax
  .endw
  mov eax, 10
.radix 10
  ret
misc_test ENDP

end
