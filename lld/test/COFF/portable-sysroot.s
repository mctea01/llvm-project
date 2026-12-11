# REQUIRES: x86
## Portable toolchain: <install root>/sysroot/msvc (xwin --use-winsysroot-style
## layout) next to <install root>/bin is an implicit /winsysroot for lld-link,
## with the machine-specific subdirectories chosen from the input objects.

# RUN: rm -rf %t.dir && mkdir -p %t.dir/bin %t.dir/lib/x86_64-pc-windows-msvc
# RUN: cp lld-link %t.dir/bin/lld-link
# RUN: yaml2obj %p/Inputs/hello32.yaml -o %t.dir/hello32.obj
# RUN: mkdir -p %t.dir/sysroot/msvc/VC/Tools/MSVC/1.1.1.1/lib/x86
# RUN: mkdir -p %t.dir/sysroot/msvc/VC/Tools/MSVC/1.1.1.1/lib/x64
# RUN: mkdir -p "%t.dir/sysroot/msvc/Windows Kits/10/Lib/10.0.1.0/um/x64"
# RUN: cp %p/Inputs/std32.lib %t.dir/sysroot/msvc/VC/Tools/MSVC/1.1.1.1/lib/x86
# RUN: cp %p/Inputs/std64.lib %t.dir/sysroot/msvc/VC/Tools/MSVC/1.1.1.1/lib/x64
# RUN: llvm-mc -filetype=obj -triple=x86_64-pc-windows-msvc %s \
# RUN:   -o %t.dir/sysroot/msvc/VC/Tools/MSVC/1.1.1.1/lib/x64/extra.obj
# RUN: llvm-mc -filetype=obj -triple=x86_64-pc-windows-msvc %s --defsym RT=1 \
# RUN:   -o %t.dir/lib/x86_64-pc-windows-msvc/rt.obj

## Default libraries come from the sysroot for the input's machine.
# RUN: %t.dir/bin/lld-link %t.dir/hello32.obj /defaultlib:std32 /entry:main@0 /out:%t.dir/a32.exe
# RUN: %t.dir/bin/lld-link %p/Inputs/hello64.obj /defaultlib:std64 /entry:main /out:%t.dir/a64.exe
# RUN: not %t.dir/bin/lld-link %p/Inputs/hello64.obj std32.lib /entry:main /out:%t.dir/b.exe 2>&1 \
# RUN:   | FileCheck --check-prefix=NO32 %s
# NO32: could not open 'std32.lib'

## Objects in the sysroot and in <root>/lib/<triple> are found by name.
# RUN: %t.dir/bin/lld-link %p/Inputs/hello64.obj extra.obj rt.obj /defaultlib:std64 \
# RUN:   /entry:main /include:extra /include:rt /out:%t.dir/c.exe

## A LIB environment variable takes precedence: the link then uses only LIB,
## not the portable sysroot, so two CRT/SDK installations are never mixed.
# RUN: mkdir -p %t.dir/envlib && cp %p/Inputs/std64.lib %t.dir/envlib/env64.lib
# RUN: env LIB=%t.dir/envlib %t.dir/bin/lld-link %p/Inputs/hello64.obj env64.lib \
# RUN:   /entry:main /out:%t.dir/d.exe
# RUN: env LIB=%t.dir/envlib not %t.dir/bin/lld-link %p/Inputs/hello64.obj \
# RUN:   /defaultlib:std64 /entry:main /out:%t.dir/d2.exe 2>&1 | FileCheck --check-prefix=NO64 %s
## /lldignoreenv ignores LIB, so the portable sysroot is used again; an empty
## LIB does not count as set.
# RUN: env LIB=%t.dir/envlib not %t.dir/bin/lld-link /lldignoreenv %p/Inputs/hello64.obj \
# RUN:   env64.lib /entry:main /out:%t.dir/d3.exe 2>&1 | FileCheck --check-prefix=NOENV %s
# NOENV: could not open 'env64.lib'
# RUN: env LIB=%t.dir/envlib %t.dir/bin/lld-link /lldignoreenv %p/Inputs/hello64.obj \
# RUN:   /defaultlib:std64 /entry:main /out:%t.dir/d4.exe
# RUN: env LIB= %t.dir/bin/lld-link %p/Inputs/hello64.obj \
# RUN:   /defaultlib:std64 /entry:main /out:%t.dir/d5.exe

## An explicit sysroot, or /portablesysroot:no, turns it off.
# RUN: not %t.dir/bin/lld-link %p/Inputs/hello64.obj /winsysroot:%t.dir/other \
# RUN:   /defaultlib:std64 /entry:main /out:%t.dir/e.exe 2>&1 | FileCheck --check-prefix=NO64 %s
# RUN: not %t.dir/bin/lld-link %p/Inputs/hello64.obj /portablesysroot:no /lldignoreenv \
# RUN:   /defaultlib:std64 /entry:main /out:%t.dir/f.exe 2>&1 | FileCheck --check-prefix=NO64 %s
# NO64: could not open 'std64.lib'

## MinGW mode never uses it.
# RUN: not %t.dir/bin/lld-link -lldmingw %p/Inputs/hello64.obj /defaultlib:std64 \
# RUN:   /entry:main /out:%t.dir/g.exe 2>&1 | FileCheck --check-prefix=MINGW %s
# MINGW: could not open 'libstd64.a'

.ifdef RT
.globl rt
rt:
.else
.globl extra
extra:
.endif
  ret
