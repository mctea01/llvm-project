// Sysroot fallback for an implicit MSVC target (a triple without an
// environment): <prefix>/sysroot/msvc, an installed Visual Studio,
// <prefix>/sysroot/mingw, then a system mingw-w64 installation.
// Visual Studio may be installed on Windows hosts.
// UNSUPPORTED: system-windows

// RUN: rm -rf %t && mkdir -p %t/empty

// --- 3. <prefix>/sysroot/mingw (llvm-mingw layout).
// RUN: mkdir -p %t/m/bin %t/m/sysroot/mingw/x86_64-w64-mingw32/include/c++/v1
// RUN: mkdir -p %t/m/sysroot/mingw/x86_64-w64-mingw32/lib
// RUN: mkdir -p %t/m/sysroot/mingw/lib/clang/21/lib/windows
// RUN: touch %t/m/sysroot/mingw/lib/clang/21/lib/windows/libclang_rt.builtins-x86_64.a
// RUN: ln -s %clang %t/m/bin/clang
// RUN: ln -s %clang %t/m/bin/clang-cl
// RUN: env -u VCToolsInstallDir -u VCINSTALLDIR PATH=%t/empty \
// RUN:   %t/m/bin/clang -no-canonical-prefixes --target=x86_64-pc-windows \
// RUN:   --driver-mode=g++ -resource-dir=%t/empty -### -x c++ %s 2>&1 \
// RUN:   | FileCheck --check-prefix=MINGW -DROOT=%t/m %s
// MINGW-NOT: warning
// MINGW: "-cc1" "-triple" "x86_64-w64-windows-gnu"
// MINGW-SAME: "-isysroot" "[[ROOT]]/sysroot/mingw"
// MINGW-SAME: "-internal-isystem" "[[ROOT]]/sysroot/mingw/x86_64-w64-mingw32/include/c++/v1"
// MINGW-SAME: "-internal-isystem" "[[ROOT]]/sysroot/mingw/x86_64-w64-mingw32/include"
// MINGW: "--sysroot=[[ROOT]]/sysroot/mingw" "-m" "i386pep"
// MINGW-SAME: "-L[[ROOT]]/sysroot/mingw/x86_64-w64-mingw32/lib"
// MINGW-SAME: "-lc++"
// MINGW-SAME: "[[ROOT]]/sysroot/mingw/lib/clang/21/lib/windows/libclang_rt.builtins-x86_64.a"
// MINGW-SAME: "-lunwind"

// Explicit options still win.
// RUN: env -u VCToolsInstallDir -u VCINSTALLDIR PATH=%t/empty \
// RUN:   %t/m/bin/clang -no-canonical-prefixes --target=x86_64-pc-windows \
// RUN:   --driver-mode=g++ -stdlib=libstdc++ -rtlib=libgcc -### -x c++ %s 2>&1 \
// RUN:   | FileCheck --check-prefix=MINGW-OPTS %s
// MINGW-OPTS: "-cc1" "-triple" "x86_64-w64-windows-gnu"
// MINGW-OPTS-NOT: "-lc++"
// MINGW-OPTS: "-lstdc++"
// MINGW-OPTS-SAME: "-lgcc"

// A triple that names the msvc environment, clang-cl, --sysroot and the
// MSVC directory options keep MSVC.
// RUN: env -u VCToolsInstallDir -u VCINSTALLDIR PATH=%t/empty \
// RUN:   %t/m/bin/clang -no-canonical-prefixes \
// RUN:   --target=x86_64-pc-windows-msvc -### -c %s 2>&1 \
// RUN:   | FileCheck --check-prefix=MSVC %s
// RUN: env -u VCToolsInstallDir -u VCINSTALLDIR PATH=%t/empty \
// RUN:   %t/m/bin/clang-cl -no-canonical-prefixes --target=x86_64-pc-windows \
// RUN:   -### -c -- %s 2>&1 | FileCheck --check-prefix=MSVC %s
// RUN: env -u VCToolsInstallDir -u VCINSTALLDIR PATH=%t/empty \
// RUN:   %t/m/bin/clang -no-canonical-prefixes --target=x86_64-pc-windows \
// RUN:   --sysroot=%t/empty -### -c %s 2>&1 | FileCheck --check-prefix=MSVC %s
// RUN: env -u VCToolsInstallDir -u VCINSTALLDIR PATH=%t/empty \
// RUN:   %t/m/bin/clang -no-canonical-prefixes --target=x86_64-pc-windows \
// RUN:   -Xmicrosoft-windows-sys-root %t/empty -### -c %s 2>&1 \
// RUN:   | FileCheck --check-prefix=MSVC %s
// RUN: env -u VCToolsInstallDir -u VCINSTALLDIR PATH=%t/empty \
// RUN:   %t/m/bin/clang -no-canonical-prefixes --target=x86_64-pc-windows \
// RUN:   -fuse-ld=lld-link -### -c %s 2>&1 | FileCheck --check-prefix=MSVC %s
// RUN: env -u VCToolsInstallDir -u VCINSTALLDIR PATH=%t/empty \
// RUN:   %t/m/bin/clang -no-canonical-prefixes --target=x86_64-pc-windows \
// RUN:   -fuse-ld=ld.lld -### -c %s 2>&1 | FileCheck --check-prefix=MSVC %s
// RUN: env -u VCToolsInstallDir -u VCINSTALLDIR PATH=%t/empty \
// RUN:   %t/m/bin/clang -no-canonical-prefixes --target=x86_64-windows-msvc \
// RUN:   -### -c %s 2>&1 | FileCheck --check-prefix=MSVC %s
// MSVC: "-cc1" "-triple" "x86_64-{{pc|unknown}}-windows-msvc

// INCLUDE or LIB set by the user select MSVC without probing any
// installation, even with <prefix>/sysroot/mingw present. Empty values do not
// count.
// RUN: env -u VCToolsInstallDir -u VCINSTALLDIR PATH=%t/empty INCLUDE=%t/empty \
// RUN:   %t/m/bin/clang -no-canonical-prefixes --target=x86_64-pc-windows \
// RUN:   -### -c %s 2>&1 | FileCheck --check-prefix=MSVC %s
// RUN: env -u VCToolsInstallDir -u VCINSTALLDIR PATH=%t/empty LIB=%t/empty \
// RUN:   %t/m/bin/clang -no-canonical-prefixes --target=x86_64-pc-windows \
// RUN:   -### -c %s 2>&1 | FileCheck --check-prefix=MSVC %s
// RUN: env -u VCToolsInstallDir -u VCINSTALLDIR PATH=%t/empty INCLUDE= LIB= \
// RUN:   %t/m/bin/clang -no-canonical-prefixes --target=x86_64-pc-windows \
// RUN:   -### -c %s 2>&1 | FileCheck --check-prefix=MINGW-TRIPLE %s
// MINGW-TRIPLE: "-cc1" "-triple" "x86_64-w64-windows-gnu"

// --- 1. A complete <prefix>/sysroot/msvc comes first.
// RUN: mkdir -p %t/m/sysroot/msvc
// RUN: env -u VCToolsInstallDir -u VCINSTALLDIR PATH=%t/empty \
// RUN:   %t/m/bin/clang -no-canonical-prefixes --target=x86_64-pc-windows \
// RUN:   -### -c %s 2>&1 | FileCheck --check-prefix=INCOMPLETE -DROOT=%t/m %s
// INCOMPLETE: warning: portable sysroot directory '[[ROOT]]/sysroot/msvc' exists but does not contain
// INCOMPLETE: "-cc1" "-triple" "x86_64-w64-windows-gnu"
// RUN: mkdir -p %t/m/sysroot/msvc/VC/Tools/MSVC "%t/m/sysroot/msvc/Windows Kits"
// RUN: env -u VCToolsInstallDir -u VCINSTALLDIR PATH=%t/empty \
// RUN:   %t/m/bin/clang -no-canonical-prefixes --target=x86_64-pc-windows \
// RUN:   -### -c %s 2>&1 | FileCheck --check-prefix=MSVC %s

// --- 2. Visual Studio from a developer command prompt comes next.
// RUN: mkdir -p %t/vs/bin/Hostx64/x64 %t/vs/lib/x64
// RUN: rm -rf %t/m/sysroot/msvc
// RUN: env -u VCINSTALLDIR VCToolsInstallDir=%t/vs PATH=%t/empty \
// RUN:   %t/m/bin/clang -no-canonical-prefixes --target=x86_64-pc-windows \
// RUN:   -### -c %s 2>&1 | FileCheck --check-prefix=MSVC %s

// --- 4. A mingw-w64 gcc in PATH.
// RUN: mkdir -p %t/s/bin %t/gcc/bin %t/gcc/x86_64-w64-mingw32/include
// RUN: mkdir -p %t/gcc/lib/gcc/x86_64-w64-mingw32/13.2.0/include/c++
// RUN: touch %t/gcc/bin/x86_64-w64-mingw32-gcc
// RUN: chmod +x %t/gcc/bin/x86_64-w64-mingw32-gcc
// RUN: ln -s %clang %t/s/bin/clang
// RUN: env -u VCToolsInstallDir -u VCINSTALLDIR PATH=%t/gcc/bin \
// RUN:   %t/s/bin/clang -no-canonical-prefixes --target=x86_64-pc-windows \
// RUN:   --driver-mode=g++ -### -x c++ %s 2>&1 | FileCheck --check-prefix=GCC -DROOT=%t/gcc %s
// GCC: "-cc1" "-triple" "x86_64-w64-windows-gnu"
// GCC-NOT: "-isysroot"
// GCC-SAME: "-internal-isystem" "[[ROOT]]/lib/gcc/x86_64-w64-mingw32/13.2.0/include/c++"
// GCC: "-m" "i386pep"
// GCC-SAME: "-lstdc++"
// GCC-SAME: "-lgcc"

// --- Nothing found: MSVC as before.
// RUN: env -u VCToolsInstallDir -u VCINSTALLDIR PATH=%t/empty \
// RUN:   %t/s/bin/clang -no-canonical-prefixes --target=x86_64-pc-windows \
// RUN:   -### -c %s 2>&1 | FileCheck --check-prefix=MSVC %s

// --- The architecture spelling found on disk is kept (i686, not i386), and
// -m32/-m64 pick the directory to probe.
// RUN: mkdir -p %t/x/bin %t/x/sysroot/mingw/i686-w64-mingw32/include
// RUN: mkdir -p %t/x/sysroot/mingw/i686-w64-mingw32/lib
// RUN: ln -s %clang %t/x/bin/clang
// RUN: env -u VCToolsInstallDir -u VCINSTALLDIR PATH=%t/empty \
// RUN:   %t/x/bin/clang -no-canonical-prefixes --target=i686-pc-windows \
// RUN:   -### -c %s 2>&1 | FileCheck --check-prefix=X86 -DROOT=%t/x %s
// RUN: env -u VCToolsInstallDir -u VCINSTALLDIR PATH=%t/empty \
// RUN:   %t/x/bin/clang -no-canonical-prefixes --target=x86_64-pc-windows \
// RUN:   -m32 -### -c %s 2>&1 | FileCheck --check-prefix=X86 -DROOT=%t/x %s
// X86: "-cc1" "-triple" "i686-w64-windows-gnu"
// X86-SAME: "-internal-isystem" "[[ROOT]]/sysroot/mingw/i686-w64-mingw32/include"
// Only a 32-bit sysroot: -m64 finds nothing and keeps MSVC.
// RUN: env -u VCToolsInstallDir -u VCINSTALLDIR PATH=%t/empty \
// RUN:   %t/x/bin/clang -no-canonical-prefixes --target=i686-pc-windows \
// RUN:   -m64 -### -c %s 2>&1 | FileCheck --check-prefix=MSVC %s
// RUN: env -u VCToolsInstallDir -u VCINSTALLDIR PATH=%t/empty \
// RUN:   %t/m/bin/clang -no-canonical-prefixes --target=i686-pc-windows \
// RUN:   -m64 -### -c %s 2>&1 | FileCheck --check-prefix=X64 %s
// X64: "-cc1" "-triple" "x86_64-w64-windows-gnu"

// --- A ucrt-only llvm-mingw tree; arm64ec shares an aarch64 tree.
// RUN: mkdir -p %t/u/bin %t/u/sysroot/mingw/x86_64-w64-mingw32ucrt/include
// RUN: mkdir -p %t/u/sysroot/mingw/aarch64-w64-mingw32/include
// RUN: ln -s %clang %t/u/bin/clang
// RUN: env -u VCToolsInstallDir -u VCINSTALLDIR PATH=%t/empty \
// RUN:   %t/u/bin/clang -no-canonical-prefixes --target=x86_64-pc-windows \
// RUN:   -### %s 2>&1 | FileCheck --check-prefix=UCRT -DROOT=%t/u %s
// UCRT: "-cc1" "-triple" "x86_64-w64-windows-gnu"
// UCRT-SAME: "-internal-isystem" "[[ROOT]]/sysroot/mingw/x86_64-w64-mingw32ucrt/include"
// UCRT: "-L[[ROOT]]/sysroot/mingw/x86_64-w64-mingw32ucrt/lib"
// RUN: env -u VCToolsInstallDir -u VCINSTALLDIR PATH=%t/empty \
// RUN:   %t/u/bin/clang -no-canonical-prefixes --target=arm64ec-pc-windows \
// RUN:   -### -c %s 2>&1 | FileCheck --check-prefix=EC -DROOT=%t/u %s
// EC: "-cc1" "-triple" "arm64ec-w64-windows-gnu"
// EC-SAME: "-internal-isystem" "[[ROOT]]/sysroot/mingw/aarch64-w64-mingw32/include"
// arm64 finds the aarch64 tree and keeps its own spelling.
// RUN: env -u VCToolsInstallDir -u VCINSTALLDIR PATH=%t/empty \
// RUN:   %t/u/bin/clang -no-canonical-prefixes --target=arm64-pc-windows \
// RUN:   -### -c %s 2>&1 | FileCheck --check-prefix=ARM64 -DROOT=%t/u %s
// ARM64: "-cc1" "-triple" "aarch64-w64-windows-gnu"
// ARM64-SAME: "-internal-isystem" "[[ROOT]]/sysroot/mingw/aarch64-w64-mingw32/include"

// --- A flat mingw-w64 tree at <clang-bin>/.. is used as the sysroot.
// RUN: mkdir -p %t/f/bin %t/f/include %t/f/lib
// RUN: touch %t/f/include/_mingw.h %t/f/lib/libkernel32.a
// RUN: ln -s %clang %t/f/bin/clang
// RUN: env -u VCToolsInstallDir -u VCINSTALLDIR PATH=%t/empty \
// RUN:   %t/f/bin/clang -no-canonical-prefixes --target=x86_64-pc-windows \
// RUN:   -### %s 2>&1 | FileCheck --check-prefix=FLAT -DROOT=%t/f %s
// FLAT: "-cc1" "-triple" "x86_64-w64-windows-gnu"
// FLAT-SAME: "-internal-isystem" "[[ROOT]]/include"
// FLAT: "-L[[ROOT]]/lib"
// The flat tree wins over a gcc in PATH, as in the MinGW toolchain.
// RUN: env -u VCToolsInstallDir -u VCINSTALLDIR PATH=%t/gcc/bin \
// RUN:   %t/f/bin/clang -no-canonical-prefixes --target=x86_64-pc-windows \
// RUN:   -### %s 2>&1 | FileCheck --check-prefix=FLAT -DROOT=%t/f %s

// --- 32-bit ARM uses the armv7 tree.
// RUN: mkdir -p %t/a/bin %t/a/sysroot/mingw/armv7-w64-mingw32/include
// RUN: ln -s %clang %t/a/bin/clang
// RUN: env -u VCToolsInstallDir -u VCINSTALLDIR PATH=%t/empty \
// RUN:   %t/a/bin/clang -no-canonical-prefixes --target=arm-pc-windows \
// RUN:   -### -c %s 2>&1 | FileCheck --check-prefix=ARM -DROOT=%t/a %s
// ARM: "-cc1" "-triple" "thumbv7-w64-windows-gnu"
// ARM-SAME: "-internal-isystem" "[[ROOT]]/sysroot/mingw/armv7-w64-mingw32/include"

// An aarch64 gcc in PATH does not serve arm64ec.
// RUN: mkdir -p %t/agcc/bin
// RUN: touch %t/agcc/bin/aarch64-w64-mingw32-gcc
// RUN: chmod +x %t/agcc/bin/aarch64-w64-mingw32-gcc
// RUN: env -u VCToolsInstallDir -u VCINSTALLDIR PATH=%t/agcc/bin \
// RUN:   %t/s/bin/clang -no-canonical-prefixes --target=arm64ec-pc-windows \
// RUN:   -### -c %s 2>&1 | FileCheck --check-prefix=ECMSVC %s
// ECMSVC: "-cc1" "-triple" "arm64ec-pc-windows-msvc
// RUN: env -u VCToolsInstallDir -u VCINSTALLDIR PATH=%t/empty \
// RUN:   %t/a/bin/clang -no-canonical-prefixes --target=thumbv7-pc-windows \
// RUN:   -### -c %s 2>&1 | FileCheck --check-prefix=ARM -DROOT=%t/a %s
