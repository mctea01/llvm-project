; RUN: llvm-mc --nasm --nasm-yasm=x64 -triple x86_64-pc-windows-msvc --nasm-preprocess-only %s | FileCheck %s --check-prefix=YASM
; RUN: llvm-mc --nasm -triple x86_64-pc-windows-msvc --nasm-preprocess-only %s | FileCheck %s --check-prefix=NASM
; RUN: llvm-mc --nasm --nasm-yasm -triple x86_64-pc-linux-gnu --nasm-preprocess-only %s | FileCheck %s --check-prefix=ELF
; In YASM mode the __YASM_*__ macros replace the __NASM_*__ ones, and
; __OUTPUT_FORMAT__ is the name given to yasm -f.

ver __YASM_MAJOR__ __YASM_MINOR__ __YASM_SUBMINOR__ __YASM_BUILD__ __YASM_VERSION_ID__ __YASM_VER__
fmt __YASM_OBJFMT__ __OUTPUT_FORMAT__
%ifdef __NASM_MAJOR__
is_nasm
%endif
%ifdef __YASM_MAJOR__
is_yasm
%endif

; YASM: ver 1 3 0 0 001030000h "1.3.0"
; YASM: fmt x64 x64
; YASM-NOT: is_nasm
; YASM: is_yasm

; NASM: fmt __YASM_OBJFMT__ win64
; NASM: is_nasm
; NASM-NOT: is_yasm

; ELF: fmt elf64 elf64
