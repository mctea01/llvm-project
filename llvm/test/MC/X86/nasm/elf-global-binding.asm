; RUN: llvm-mc --nasm -triple x86_64-pc-linux-gnu -filetype=obj %s -o %t.o
; RUN: llvm-objdump -d --no-show-raw-insn %t.o | FileCheck %s --check-prefix=DIS
; RUN: llvm-readobj -r %t.o | FileCheck %s --check-prefix=REL
; RUN: llvm-nasm -f elf32 -DB32 %s -o %t32.o
; RUN: llvm-objdump -d --no-show-raw-insn %t32.o | FileCheck %s --check-prefix=DIS32
; RUN: llvm-readobj -r %t32.o | FileCheck %s --check-prefix=REL32
; RUN: llvm-mc --nasm --nasm-yasm -triple x86_64-pc-linux-gnu -filetype=obj %s -o %ty.o
; RUN: llvm-readobj -r %ty.o | FileCheck %s --check-prefix=YASM
; NASM 3.02's ELF semantics: a reference to a defined global symbol binds
; locally, like one to a local symbol. Within its section it is resolved
; (JMP takes its short form); otherwise it is relocated against the section
; symbol, unless "wrt ..sym" asks for the symbol itself. A branch to an
; undefined symbol takes R_X86_64_PC32, and R_X86_64_PLT32 only with
; "wrt ..plt". The bytes and relocations are NASM 3.02's. YASM mode keeps
; LLVM's usual ELF semantics.

%ifdef B32
bits 32
global g32
extern ext32
g32: nop
call ext32
call g32
jmp g32
call ext32 wrt ..plt
; DIS32:      1: calll
; DIS32-NEXT: 6: calll 0x0 <g32>
; DIS32-NEXT: b: jmp 0x0 <g32>
; DIS32-NEXT: d: calll
; REL32:      0x2 R_386_PC32 ext32
; REL32-NEXT: 0xE R_386_PLT32 ext32
; REL32-NEXT: }
%else
bits 64
global g, gd
extern ext
section .text
g: nop
jmp g
jmp loc
call g
call ext
jmp ext
call ext wrt ..plt
mov eax, [rel g]
mov eax, [rel dat]
mov eax, [rel gd]
lea rax, [rel ext]
dq g
dq dat
dq g wrt ..sym
dq gd wrt ..sym
dq gd+4
loc: ret
section .data
dat: dd 1
gd: dd 2
; DIS:      1: jmp 0x0 <g>
; DIS-NEXT: 3: jmp 0x5a <loc>
; DIS-NEXT: 5: callq 0x0 <g>
; DIS:      19: movl -0x1f(%rip), %eax
; REL:      .rela.text {
; REL-NEXT:   0xB R_X86_64_PC32 ext 0xFFFFFFFFFFFFFFFC
; REL-NEXT:   0x10 R_X86_64_PC32 ext 0xFFFFFFFFFFFFFFFC
; REL-NEXT:   0x15 R_X86_64_PLT32 ext 0xFFFFFFFFFFFFFFFC
; REL-NEXT:   0x21 R_X86_64_PC32 .data 0xFFFFFFFFFFFFFFFC
; REL-NEXT:   0x27 R_X86_64_PC32 .data 0x0
; REL-NEXT:   0x2E R_X86_64_PC32 ext 0xFFFFFFFFFFFFFFFC
; REL-NEXT:   0x32 R_X86_64_64 .text 0x0
; REL-NEXT:   0x3A R_X86_64_64 .data 0x0
; REL-NEXT:   0x42 R_X86_64_64 g 0x0
; REL-NEXT:   0x4A R_X86_64_64 gd 0x0
; REL-NEXT:   0x52 R_X86_64_64 .data 0x8
; REL-NEXT: }
; YASM:      0x2 R_X86_64_PLT32 g 0xFFFFFFFFFFFFFFFC
; YASM-NEXT: 0x9 R_X86_64_PLT32 g 0xFFFFFFFFFFFFFFFC
; YASM-NEXT: 0xE R_X86_64_PLT32 ext 0xFFFFFFFFFFFFFFFC
%endif
