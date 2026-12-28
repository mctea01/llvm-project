// The GNUstep sysroot for MSVC targets, with clang and clang-cl.  Unlike
// gnustep-sysroot.m this runs on Windows hosts too: -ccc-install-dir stands
// for the toolchain's bin directory.

// RUN: rm -rf %t && mkdir -p %t/bin
// RUN: mkdir -p %t/sysroot/gnustep/include/objc
// RUN: touch %t/sysroot/gnustep/include/objc/runtime.h
// RUN: mkdir -p %t/sysroot/gnustep/include/x86_64-pc-windows-msvc
// RUN: mkdir -p %t/sysroot/gnustep/lib/x86_64-pc-windows-msvc/mt
// RUN: touch %t/sysroot/gnustep/lib/x86_64-pc-windows-msvc/objc.lib
// RUN: touch %t/sysroot/gnustep/lib/x86_64-pc-windows-msvc/libobjc.lib
// RUN: touch %t/sysroot/gnustep/lib/x86_64-pc-windows-msvc/mt/objc.lib
// RUN: touch %t/sysroot/gnustep/lib/x86_64-pc-windows-msvc/mt/libobjc.lib

// DEFINE: %{clang} = %clang -ccc-install-dir %t/bin --target=x86_64-pc-windows-msvc -fuse-ld=lld-link
// DEFINE: %{cl} = %clang_cl /clang:-ccc-install-dir /clang:%t/bin --target=x86_64-pc-windows-msvc -fuse-ld=lld

// The CRT chooses the directory.
// RUN: %{clang} -### %s 2>&1 | FileCheck --check-prefixes=SHARED,MT %s
// RUN: %{clang} -fms-runtime-lib=dll -### %s 2>&1 | FileCheck --check-prefixes=SHARED,MD %s
// RUN: %{cl} /MT -### -- %s 2>&1 | FileCheck --check-prefixes=SHARED,MT %s
// RUN: %{cl} /MD -### -- %s 2>&1 | FileCheck --check-prefixes=SHARED,MD %s
// SHARED: "-cc1"
// SHARED-SAME: "-DGNUSTEP_WITH_DLL"
// SHARED-NOT: dispatch_STATIC
// SHARED-SAME: "-internal-isystem" "{{[^"]*}}sysroot{{/|\\\\}}gnustep{{/|\\\\}}include{{/|\\\\}}x86_64-pc-windows-msvc"
// SHARED-SAME: "-fobjc-runtime=gnustep-2.2"
// MT: "-libpath:{{[^"]*}}x86_64-pc-windows-msvc{{/|\\\\}}mt"
// MT-SAME: x86_64-pc-windows-msvc{{/|\\\\}}mt{{/|\\\\}}gnustep-base.lib" "{{[^"]*}}x86_64-pc-windows-msvc{{/|\\\\}}mt{{/|\\\\}}objc.lib"
// MD: "-libpath:{{[^"]*}}lib{{/|\\\\}}x86_64-pc-windows-msvc"
// MD-SAME: lib{{/|\\\\}}x86_64-pc-windows-msvc{{/|\\\\}}gnustep-base.lib" "{{[^"]*}}lib{{/|\\\\}}x86_64-pc-windows-msvc{{/|\\\\}}objc.lib"

// -static-libobjc and -no-gnustep-sysroot are clang-cl options too.
// RUN: %{clang} -static-libobjc -### %s 2>&1 | FileCheck --check-prefix=STATIC --implicit-check-not=warning: %s
// RUN: %{cl} -static-libobjc -### -- %s 2>&1 | FileCheck --check-prefix=STATIC --implicit-check-not=warning: %s
// STATIC: "-cc1"
// STATIC-SAME: "-DOBJC_STATIC"
// STATIC-SAME: "-static-libclosure"
// STATIC: "-wholearchive:{{[^"]*}}libgnustep-base.lib" "-wholearchive:{{[^"]*}}libobjc.lib" "{{[^"]*}}libgnustep-ffi.lib"
// RUN: %{clang} -no-gnustep-sysroot -### %s 2>&1 | FileCheck --check-prefix=NONE --implicit-check-not=warning: %s
// RUN: %{cl} -no-gnustep-sysroot -### -- %s 2>&1 | FileCheck --check-prefix=NONE --implicit-check-not=warning: %s
// NONE: "-cc1"
// NONE-NOT: {{sysroot(/|\\\\)gnustep}}

// 32-bit names have an underscore.
// RUN: mkdir -p %t/sysroot/gnustep/include/i686-pc-windows-msvc
// RUN: mkdir -p %t/sysroot/gnustep/lib/i686-pc-windows-msvc/mt
// RUN: touch %t/sysroot/gnustep/lib/i686-pc-windows-msvc/mt/objc.lib
// RUN: %{clang} --target=i686-pc-windows-msvc -### %s 2>&1 | FileCheck --check-prefix=X86 %s
// X86: "-include:_NSLog"

// Build systems pass -static-libobjc to C sources as well.
// RUN: %{clang} -static-libobjc -### -c -x c %s 2>&1 | FileCheck --check-prefix=NONE --implicit-check-not=warning: %s
