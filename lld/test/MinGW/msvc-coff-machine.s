# REQUIRES: x86, aarch64
## --msvc-coff without -m takes the machine from the first input object
## instead of the host (and needs no -m to select the PE driver).

# RUN: rm -rf %t && mkdir %t
# RUN: llvm-mc -filetype=obj -triple=i686-pc-windows-msvc %s -o %t/x86.obj
# RUN: llvm-mc -filetype=obj -triple=x86_64-pc-windows-msvc %s -o %t/x64.obj
# RUN: llvm-mc -filetype=obj -triple=aarch64-pc-windows-msvc %s -o %t/arm64.obj

# RUN: ld.lld -### --msvc-coff %t/x86.obj 2>&1 | FileCheck --check-prefix=X86 %s
# X86: -machine:x86
# X86-SAME: -alternatename:__image_base__=___ImageBase
# RUN: ld.lld -### --msvc-coff %t/x64.obj 2>&1 | FileCheck --check-prefix=X64 %s
# X64: -machine:x64
# X64-SAME: -alternatename:__image_base__=__ImageBase
# RUN: ld.lld -### --msvc-coff %t/arm64.obj 2>&1 | FileCheck --check-prefix=ARM64 %s
# ARM64: -machine:arm64

## An explicit -m wins.
# RUN: ld.lld -### -m arm64pe --msvc-coff %t/x86.obj 2>&1 | FileCheck --check-prefix=ARM64 %s

## The entry point decoration follows the inferred machine.
# RUN: ld.lld --msvc-coff --subsystem console -e _start -Xlink=-safeseh:no -o %t/x86.exe %t/x86.obj
# RUN: ld.lld --msvc-coff --subsystem console -e _start -o %t/arm64.exe %t/arm64.obj

.globl _start
_start:
