// clang-cl /GL produces fat ThinLTO objects, which any COFF linker can link.
// RUN: %clang_cl -### /c /GL -- %s 2>&1 | FileCheck -check-prefix=GL %s
// RUN: %clang_cl -### /c /GL -fuse-ld=lld -- %s 2>&1 | FileCheck -check-prefix=GL %s
// GL-NOT: warning:
// GL: "-cc1"
// GL-SAME: "-flto=thin"
// GL-SAME: "-ffat-lto-objects"

// Linking with link.exe is allowed because the objects are fat.
// RUN: %clang_cl -### /GL -fuse-ld=link -- %s 2>&1 | FileCheck -check-prefix=GL-LINK %s
// GL-LINK-NOT: LTO requires -fuse-ld=lld
// GL-LINK: "-ffat-lto-objects"

// An explicit -flto=, -fno-lto or -fno-fat-lto-objects wins over /GL.
// RUN: %clang_cl -### /c /GL -flto=full -- %s 2>&1 | FileCheck -check-prefix=GL-FULL %s
// GL-FULL: "-flto=full"
// GL-FULL-NOT: "-ffat-lto-objects"
// RUN: %clang_cl -### /c /GL /clang:-fno-fat-lto-objects -- %s 2>&1 | FileCheck -check-prefix=GL-THIN %s
// GL-THIN: "-flto=thin"
// GL-THIN-NOT: "-ffat-lto-objects"
// RUN: %clang_cl -### /c /GL -fno-lto -- %s 2>&1 | FileCheck -check-prefix=GL-OFF %s
// RUN: %clang_cl -### /c /GL /GL- -- %s 2>&1 | FileCheck -check-prefix=GL-OFF %s
// GL-OFF-NOT: "-flto=

// /MP is accepted silently; an invalid count is rejected.
// RUN: %clang_cl -### /c /MP -- %s 2>&1 | FileCheck -check-prefix=MP %s
// RUN: %clang_cl -### /c /MP4 -- %s 2>&1 | FileCheck -check-prefix=MP %s
// MP-NOT: /MP
// RUN: not %clang_cl -### /c /MPx -- %s 2>&1 | FileCheck -check-prefix=MP-BAD %s
// MP-BAD: invalid integral value 'x' in '/MPx'

// The execution checks below need the X86 backend.
// REQUIRES: x86-registered-target

// /MP compiles the translation units concurrently; /showFilenames still echoes
// every name.
// RUN: rm -rf %t && split-file %s %t
// RUN: %clang_cl --target=x86_64-pc-windows-msvc /c /MP2 /showFilenames /Fo%t/ \
// RUN:   %t/a.c %t/b.c %t/c.c 2>&1 | FileCheck -check-prefix=MP-RUN %s
// MP-RUN-DAG: a.c
// MP-RUN-DAG: b.c
// MP-RUN-DAG: c.c
// RUN: ls %t/a.obj %t/b.obj %t/c.obj

// A failing translation unit fails the whole compilation and skips the link.
// RUN: not %clang_cl --target=x86_64-pc-windows-msvc /MP /Fe%t/x.exe /Fo%t/ \
// RUN:   %t/a.c %t/bad.c 2>&1 | FileCheck -check-prefix=MP-FAIL %s
// MP-FAIL: bad.c
// MP-FAIL: error: unknown type name 'nope'
// MP-FAIL-NOT: lld-link
// MP-FAIL-NOT: link.exe

//--- a.c
int a(void) { return 1; }
//--- b.c
int b(void) { return 2; }
//--- c.c
int c(void) { return 3; }
//--- bad.c
nope x;
