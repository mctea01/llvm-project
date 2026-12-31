// Portable GNUstep sysroot: <prefix>/sysroot/gnustep next to <prefix>/bin
// provides libobjc2 and gnustep-base for Objective-C.
// UNSUPPORTED: system-windows

// RUN: rm -rf %t && mkdir -p %t/bin
// RUN: mkdir -p %t/sysroot/gnustep/include/objc
// RUN: touch %t/sysroot/gnustep/include/objc/runtime.h
// RUN: mkdir -p %t/sysroot/gnustep/include/x86_64-unknown-linux-gnu
// RUN: mkdir -p %t/sysroot/gnustep/lib/x86_64-unknown-linux-gnu
// RUN: mkdir -p %t/sysroot/gnustep/include/x86_64-w64-windows-gnu
// RUN: mkdir -p %t/sysroot/gnustep/lib/x86_64-w64-windows-gnu
// RUN: mkdir -p %t/sysroot/gnustep/include/x86_64-pc-windows-msvc
// RUN: mkdir -p %t/sysroot/gnustep/lib/x86_64-pc-windows-msvc/mt
// RUN: touch %t/sysroot/gnustep/lib/x86_64-unknown-linux-gnu/libobjc.so
// RUN: touch %t/sysroot/gnustep/lib/x86_64-w64-windows-gnu/libobjc.dll.a
// RUN: touch %t/sysroot/gnustep/lib/x86_64-pc-windows-msvc/mt/objc.lib
// RUN: ln -s %clang %t/bin/clang
// RUN: touch %t/a.o

// Objective-C defaults to the non-fragile GNUstep 2.2 runtime with blocks,
// the macros of gnustep-config --objc-flags and the sysroot headers.
// RUN: %t/bin/clang -no-canonical-prefixes --target=x86_64-unknown-linux-gnu \
// RUN:   -### -c %s 2>&1 | FileCheck --check-prefix=CC1 -DROOT=%t %s
// CC1: "-cc1"
// CC1-SAME: "-DGNUSTEP" "-DGNUSTEP_BASE_LIBRARY=1" "-DGNUSTEP_RUNTIME=1" "-D_NONFRAGILE_ABI=1" "-D_NATIVE_OBJC_EXCEPTIONS"
// CC1-SAME: "-internal-isystem" "[[ROOT]]/sysroot/gnustep/include/x86_64-unknown-linux-gnu"
// CC1-SAME: "-internal-isystem" "[[ROOT]]/sysroot/gnustep/include"
// CC1-SAME: "-fblocks"
// CC1-SAME: "-fobjc-runtime=gnustep-2.2"
// CC1-SAME: "-fobjc-exceptions"
// CC1-NOT: GNUSTEP_WITH_DLL
// CC1-NOT: static-libclosure

// The user's macros come after the defaults, so they can undo them.
// RUN: %t/bin/clang -no-canonical-prefixes --target=x86_64-unknown-linux-gnu \
// RUN:   -UGNUSTEP -### -c %s 2>&1 | FileCheck --check-prefix=UNDEF %s
// UNDEF: "-D_NATIVE_OBJC_EXCEPTIONS"
// UNDEF-SAME: "-U" "GNUSTEP"

// An explicit runtime or ABI wins; only GNUstep runtimes use the sysroot.
// RUN: %t/bin/clang -no-canonical-prefixes --target=x86_64-unknown-linux-gnu \
// RUN:   -fobjc-runtime=gnustep-2.0 -### -c %s 2>&1 \
// RUN:   | FileCheck --check-prefix=GS20 %s
// GS20: "-DGNUSTEP"
// GS20-SAME: "-fobjc-runtime=gnustep-2.0"
// RUN: %t/bin/clang -no-canonical-prefixes --target=x86_64-unknown-linux-gnu \
// RUN:   -fobjc-runtime=gcc -### -c %s 2>&1 | FileCheck --check-prefix=NOGS %s
// RUN: %t/bin/clang -no-canonical-prefixes --target=x86_64-unknown-linux-gnu \
// RUN:   -fno-objc-nonfragile-abi -### -c %s 2>&1 \
// RUN:   | FileCheck --check-prefix=NOGS %s
// RUN: %t/bin/clang -no-canonical-prefixes --target=x86_64-unknown-linux-gnu \
// RUN:   -fobjc-abi-version=1 -### -c %s 2>&1 | FileCheck --check-prefix=NOGS %s
// NOGS-NOT: GNUSTEP
// NOGS-NOT: sysroot/gnustep
// NOGS-NOT: gnustep-2.2

// -no-gnustep-sysroot turns it all off (the sysroot's own build uses it).
// RUN: %t/bin/clang -no-canonical-prefixes --target=x86_64-unknown-linux-gnu \
// RUN:   -no-gnustep-sysroot -fuse-ld=ld -### %s 2>&1 \
// RUN:   | FileCheck --check-prefix=NOGS --implicit-check-not=warning: %s

// C sources and -nostdinc do not get the headers. -no-gnustep-sysroot is
// accepted quietly for C sources too.
// RUN: %t/bin/clang -no-canonical-prefixes --target=x86_64-unknown-linux-gnu \
// RUN:   -### -c -x c %s 2>&1 | FileCheck --check-prefix=NOGS %s
// RUN: %t/bin/clang -no-canonical-prefixes --target=x86_64-unknown-linux-gnu \
// RUN:   -no-gnustep-sysroot -### -c -x c %s 2>&1 \
// RUN:   | FileCheck --check-prefix=NOGS --implicit-check-not=warning: %s
// RUN: %t/bin/clang -no-canonical-prefixes --target=x86_64-unknown-linux-gnu \
// RUN:   -nostdinc -### -c %s 2>&1 | FileCheck --check-prefix=NOINC %s
// NOINC: "-DGNUSTEP"
// NOINC-NOT: sysroot/gnustep

// Linking: the shared libraries.
// RUN: %t/bin/clang -no-canonical-prefixes --target=x86_64-unknown-linux-gnu \
// RUN:   -fuse-ld=ld -### %s 2>&1 | FileCheck --check-prefix=LDSH -DROOT=%t %s
// LDSH: "-L[[ROOT]]/sysroot/gnustep/lib/x86_64-unknown-linux-gnu"
// LDSH-SAME: "--push-state" "--no-as-needed" "-lgnustep-base" "--pop-state" "-lobjc"
// LDSH-NOT: c++

// -static-libobjc (or -static) links the archives whole, since classes are
// only looked up at run time, and adds what libobjc needs.
// RUN: %t/bin/clang -no-canonical-prefixes --target=x86_64-unknown-linux-gnu \
// RUN:   -fuse-ld=ld -static-libobjc -### %s 2>&1 \
// RUN:   | FileCheck --check-prefix=LDST -DLIB=%t/sysroot/gnustep/lib/x86_64-unknown-linux-gnu %s
// RUN: %t/bin/clang -no-canonical-prefixes --target=x86_64-unknown-linux-gnu \
// RUN:   -fuse-ld=ld -static -### %s 2>&1 \
// RUN:   | FileCheck --check-prefix=LDST -DLIB=%t/sysroot/gnustep/lib/x86_64-unknown-linux-gnu %s
// LDST: "--whole-archive" "[[LIB]]/libgnustep-base.a" "[[LIB]]/libobjc.a" "--no-whole-archive" "[[LIB]]/libgnustep-ffi.a"
// LDST-SAME: "-lm" "-ldl" "-lrt" "-lpthread"
// LDST-SAME: "-l{{(std)?}}c++"

// The build lists what a static gnustep-base needs, ICU included when it
// was built with it, in libgnustep-base.deps; only -L and -l lines are used.
// RUN: printf '%%s\n' -L/opt/icu/lib -licui18n -licuuc -licudata '# x' -lm -lpthread > %t/sysroot/gnustep/lib/x86_64-unknown-linux-gnu/libgnustep-base.deps
// RUN: %t/bin/clang -no-canonical-prefixes --target=x86_64-unknown-linux-gnu \
// RUN:   -fuse-ld=ld -static-libobjc -### %s 2>&1 \
// RUN:   | FileCheck --check-prefix=LDDEPS %s
// RUN: %t/bin/clang -no-canonical-prefixes --target=x86_64-unknown-linux-gnu \
// RUN:   -fuse-ld=ld -### %s 2>&1 \
// RUN:   | FileCheck --check-prefix=LDSH --implicit-check-not=-licu --implicit-check-not=/opt/icu -DROOT=%t %s
// RUN: rm %t/sysroot/gnustep/lib/x86_64-unknown-linux-gnu/libgnustep-base.deps
// LDDEPS: "--no-whole-archive" "{{.*}}libgnustep-ffi.a" "-L/opt/icu/lib" "-licui18n" "-licuuc" "-licudata" "-lm" "-lpthread" "-l{{(std)?}}c++"

// A static link replaces the program's -lgnustep-gui (with gnustep-back after
// it), -lgnustep-corebase and -ldispatch with the archives, the GNUstep ones
// whole, and reads their .deps files; a shared link keeps the -l options.
// RUN: touch %t/sysroot/gnustep/lib/x86_64-unknown-linux-gnu/libgnustep-gui.a
// RUN: touch %t/sysroot/gnustep/lib/x86_64-unknown-linux-gnu/libgnustep-back.a
// RUN: touch %t/sysroot/gnustep/lib/x86_64-unknown-linux-gnu/libdispatch.a
// RUN: printf '%%s\n' -lX11 > %t/sysroot/gnustep/lib/x86_64-unknown-linux-gnu/libgnustep-back.deps
// RUN: printf '%%s\n' -l:libgnustep-tiff.a > %t/sysroot/gnustep/lib/x86_64-unknown-linux-gnu/libgnustep-gui.deps
// RUN: %t/bin/clang -no-canonical-prefixes --target=x86_64-unknown-linux-gnu \
// RUN:   -fuse-ld=ld -static-libobjc -lgnustep-gui -ldispatch -### %s 2>&1 \
// RUN:   | FileCheck --check-prefix=LDGUI -DLIB=%t/sysroot/gnustep/lib/x86_64-unknown-linux-gnu %s
// LDGUI: "--whole-archive" "[[LIB]]/libgnustep-gui.a" "--no-whole-archive" "--whole-archive" "[[LIB]]/libgnustep-back.a" "--no-whole-archive" "[[LIB]]/libdispatch.a"
// LDGUI-SAME: "--whole-archive" "[[LIB]]/libgnustep-base.a"
// LDGUI-SAME: "-lX11" "-l:libgnustep-tiff.a" "-lm"
// RUN: %t/bin/clang -no-canonical-prefixes --target=x86_64-unknown-linux-gnu \
// RUN:   -fuse-ld=ld -lgnustep-gui -ldispatch -### %s 2>&1 \
// RUN:   | FileCheck --check-prefix=LDGUISH --implicit-check-not=gnustep-back --implicit-check-not=libdispatch.a %s
// LDGUISH: "-lgnustep-gui" "-ldispatch"
// A library that is named twice (build systems do) is linked once, and
// gnustep-corebase works like gnustep-gui.
// RUN: touch %t/sysroot/gnustep/lib/x86_64-unknown-linux-gnu/libgnustep-corebase.a
// RUN: %t/bin/clang -no-canonical-prefixes --target=x86_64-unknown-linux-gnu \
// RUN:   -fuse-ld=ld -static-libobjc -lgnustep-corebase -ldispatch -lgnustep-corebase -ldispatch -### %s 2>&1 \
// RUN:   | FileCheck --check-prefix=LDCORE --implicit-check-not=-lgnustep-corebase --implicit-check-not=-ldispatch \
// RUN:       -DLIB=%t/sysroot/gnustep/lib/x86_64-unknown-linux-gnu %s
// LDCORE: "--whole-archive" "[[LIB]]/libgnustep-corebase.a" "--no-whole-archive" "[[LIB]]/libdispatch.a" "[[LIB]]/libdispatch.a"
// RUN: rm %t/sysroot/gnustep/lib/x86_64-unknown-linux-gnu/libgnustep-*.deps

// A sysroot with only the static libraries is used statically.
// RUN: mkdir -p %t/sysroot/gnustep/include/i686-w64-windows-gnu
// RUN: mkdir -p %t/sysroot/gnustep/lib/i686-w64-windows-gnu
// RUN: touch %t/sysroot/gnustep/lib/i686-w64-windows-gnu/libobjc.a
// RUN: %t/bin/clang -no-canonical-prefixes --target=i686-w64-mingw32 \
// RUN:   -### %s 2>&1 \
// RUN:   | FileCheck --check-prefix=MINGWST -DLIB=%t/sysroot/gnustep/lib/i686-w64-windows-gnu %s

// A relocatable link leaves the runtime unresolved.
// RUN: %t/bin/clang -no-canonical-prefixes --target=x86_64-unknown-linux-gnu \
// RUN:   -fuse-ld=ld -r -### %s 2>&1 | FileCheck --check-prefix=LDOBJ %s

// Only Objective-C inputs pull in the libraries; -fobjc-link-runtime asks for
// them when linking objects. -nodefaultlibs and -nostdlib leave them out.
// RUN: %t/bin/clang -no-canonical-prefixes --target=x86_64-unknown-linux-gnu \
// RUN:   -fuse-ld=ld -### %t/a.o 2>&1 | FileCheck --check-prefix=LDOBJ %s
// LDOBJ: sysroot/gnustep/lib
// LDOBJ-NOT: -lobjc
// RUN: %t/bin/clang -no-canonical-prefixes --target=x86_64-unknown-linux-gnu \
// RUN:   -fuse-ld=ld -fobjc-link-runtime -### %t/a.o 2>&1 \
// RUN:   | FileCheck --check-prefix=LDSH -DROOT=%t %s
// RUN: %t/bin/clang -no-canonical-prefixes --target=x86_64-unknown-linux-gnu \
// RUN:   -fuse-ld=ld -nodefaultlibs -### %s 2>&1 \
// RUN:   | FileCheck --check-prefix=LDOBJ %s
// RUN: %t/bin/clang -no-canonical-prefixes --target=x86_64-unknown-linux-gnu \
// RUN:   -fuse-ld=ld -nostdlib -### %s 2>&1 | FileCheck --check-prefix=NOLIB %s
// NOLIB-NOT: sysroot/gnustep/lib

// MinGW: the DLLs by default; @catch needs the C++ runtime.
// RUN: %t/bin/clang -no-canonical-prefixes --target=x86_64-w64-mingw32 \
// RUN:   -### %s 2>&1 | FileCheck --check-prefix=MINGW -DROOT=%t %s
// MINGW: "-cc1"
// MINGW-SAME: "-DGNUSTEP_WITH_DLL"
// MINGW-SAME: "-internal-isystem" "[[ROOT]]/sysroot/gnustep/include/x86_64-w64-windows-gnu"
// MINGW: "-L[[ROOT]]/sysroot/gnustep/lib/x86_64-w64-windows-gnu"
// MINGW-SAME: "-u" "NSLog" "-lgnustep-base" "-lobjc"
// MINGW-SAME: "-l{{(std)?}}c++"
// RUN: %t/bin/clang -no-canonical-prefixes --target=x86_64-w64-mingw32 \
// RUN:   -static-libobjc -### %s 2>&1 \
// RUN:   | FileCheck --check-prefix=MINGWST -DLIB=%t/sysroot/gnustep/lib/x86_64-w64-windows-gnu %s
// MINGWST: "-cc1"
// MINGWST-SAME: "-DOBJC_STATIC"
// MINGWST-SAME: "-static-libclosure"
// MINGWST: "--whole-archive" "[[LIB]]/libgnustep-base.a" "[[LIB]]/libobjc.a" "--no-whole-archive" "[[LIB]]/libgnustep-ffi.a"
// MINGWST-SAME: "-lws2_32"

// RUN: touch %t/sysroot/gnustep/lib/x86_64-w64-windows-gnu/libgnustep-gui.a
// RUN: touch %t/sysroot/gnustep/lib/x86_64-w64-windows-gnu/libgnustep-back.a
// RUN: %t/bin/clang -no-canonical-prefixes --target=x86_64-w64-mingw32 \
// RUN:   -static-libobjc -lgnustep-gui -### %s 2>&1 \
// RUN:   | FileCheck --check-prefix=MINGWGUI -DLIB=%t/sysroot/gnustep/lib/x86_64-w64-windows-gnu %s
// MINGWGUI: "--whole-archive" "[[LIB]]/libgnustep-gui.a" "--no-whole-archive" "--whole-archive" "[[LIB]]/libgnustep-back.a" "--no-whole-archive"

// MSVC: /MT (the default) uses lib/<triple>/mt; there are no /MD libraries
// in this tree, so /MD warns and leaves the sysroot out.
// RUN: %t/bin/clang -no-canonical-prefixes --target=x86_64-pc-windows-msvc \
// RUN:   -fuse-ld=lld-link -### %s 2>&1 \
// RUN:   | FileCheck --check-prefix=MSVCMT -DLIB=%t/sysroot/gnustep/lib/x86_64-pc-windows-msvc/mt %s
// MSVCMT: "-cc1"
// MSVCMT-SAME: "-DGNUSTEP_WITH_DLL"
// MSVCMT: "-libpath:[[LIB]]"
// MSVCMT-SAME: "-include:NSLog" "[[LIB]]/gnustep-base.lib" "[[LIB]]/objc.lib"
// RUN: %t/bin/clang -no-canonical-prefixes --target=x86_64-pc-windows-msvc \
// RUN:   -fuse-ld=lld-link -static-libobjc -### %s 2>&1 \
// RUN:   | FileCheck --check-prefix=MSVCST -DLIB=%t/sysroot/gnustep/lib/x86_64-pc-windows-msvc/mt %s
// MSVCST: "-cc1"
// MSVCST-SAME: "-DOBJC_STATIC"
// MSVCST-NOT: "-Ddispatch_STATIC"
// MSVCST-SAME: "-static-libclosure"
// MSVCST: "-wholearchive:[[LIB]]/libgnustep-base.lib" "-wholearchive:[[LIB]]/libobjc.lib" "[[LIB]]/libgnustep-ffi.lib"
// RUN: touch %t/sysroot/gnustep/lib/x86_64-pc-windows-msvc/mt/libgnustep-gui.lib
// RUN: touch %t/sysroot/gnustep/lib/x86_64-pc-windows-msvc/mt/libgnustep-back.lib
// RUN: touch %t/sysroot/gnustep/lib/x86_64-pc-windows-msvc/mt/libdispatch.lib
// RUN: mkdir -p %t/sysroot/gnustep/include/x86_64-pc-windows-msvc/dispatch
// RUN: touch %t/sysroot/gnustep/include/x86_64-pc-windows-msvc/dispatch/dispatch.h
// RUN: %t/bin/clang -no-canonical-prefixes --target=x86_64-pc-windows-msvc \
// RUN:   -fuse-ld=lld-link -static-libobjc -lgnustep-gui -ldispatch -### %s 2>&1 \
// RUN:   | FileCheck --check-prefix=MSVCGUI -DLIB=%t/sysroot/gnustep/lib/x86_64-pc-windows-msvc/mt %s
// MSVCGUI: "-cc1"
// MSVCGUI-SAME: "-Ddispatch_STATIC"
// MSVCGUI: "-wholearchive:[[LIB]]/libgnustep-gui.lib" "-wholearchive:[[LIB]]/libgnustep-back.lib" "[[LIB]]/libdispatch.lib"
// MSVCGUI-SAME: "-wholearchive:[[LIB]]/libgnustep-base.lib"
// RUN: %t/bin/clang -no-canonical-prefixes --target=x86_64-pc-windows-msvc \
// RUN:   -fms-runtime-lib=dll -### -c %s 2>&1 | FileCheck --check-prefix=MSVCMD %s
// MSVCMD: warning: GNUstep sysroot '{{.*}}sysroot{{/|\\\\}}gnustep' has no headers or libraries for target 'x86_64-pc-windows-msvc'; it is not used
// MSVCMD-NOT: sysroot/gnustep/include

// Darwin uses the system runtime.
// RUN: %t/bin/clang -no-canonical-prefixes --target=x86_64-apple-macosx \
// RUN:   -### -c %s 2>&1 | FileCheck --check-prefix=NOGS %s

// A target without a directory is diagnosed once and the sysroot is skipped.
// RUN: %t/bin/clang -no-canonical-prefixes --target=aarch64-unknown-linux-gnu \
// RUN:   -### -c %s 2>&1 | FileCheck --check-prefix=NOTGT %s
// NOTGT: warning: GNUstep sysroot '{{.*}}' has no headers or libraries for target 'aarch64-unknown-linux-gnu'; it is not used [-Wgnustep-sysroot]
// NOTGT-NOT: GNUSTEP
// NOTGT-NOT: gnustep-2.2
