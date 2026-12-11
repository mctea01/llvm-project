// Portable MSVC toolchain: <prefix>/sysroot/msvc (xwin --use-winsysroot-style
// layout) next to <prefix>/bin is used as an implicit /winsysroot.
// UNSUPPORTED: system-windows

// RUN: rm -rf %t && mkdir -p %t/bin %t/include %t/lib
// RUN: mkdir -p %t/sysroot/msvc/VC/Tools/MSVC/14.44.35207/include
// RUN: mkdir -p %t/sysroot/msvc/VC/Tools/MSVC/14.44.35207/lib/x64
// RUN: mkdir -p "%t/sysroot/msvc/Windows Kits/10/Include/10.0.26100.0/ucrt"
// RUN: mkdir -p "%t/sysroot/msvc/Windows Kits/10/Include/10.0.26100.0/um"
// RUN: mkdir -p "%t/sysroot/msvc/Windows Kits/10/Include/10.0.26100.0/shared"
// RUN: mkdir -p "%t/sysroot/msvc/Windows Kits/10/Include/10.0.26100.0/winrt"
// RUN: mkdir -p "%t/sysroot/msvc/Windows Kits/10/Lib/10.0.26100.0/ucrt/x64"
// RUN: mkdir -p "%t/sysroot/msvc/Windows Kits/10/Lib/10.0.26100.0/um/x64"
// RUN: ln -s %clang %t/bin/clang
// RUN: ln -s %clang %t/bin/clang-cl

// Include paths come from the portable sysroot; the global <prefix>/include
// comes last.
// RUN: %t/bin/clang -no-canonical-prefixes \
// RUN:   --target=x86_64-pc-windows-msvc -### -c %s 2>&1 \
// RUN:   | FileCheck --check-prefix=INC -DROOT=%t %s
// INC: "-internal-isystem" "[[ROOT]]/sysroot/msvc/VC/Tools/MSVC/14.44.35207/include"
// INC: "-internal-isystem" "[[ROOT]]/sysroot/msvc/Windows Kits/10/Include/10.0.26100.0/ucrt"
// INC: "-internal-isystem" "[[ROOT]]/sysroot/msvc/Windows Kits/10/Include/10.0.26100.0/shared"
// INC: "-internal-isystem" "[[ROOT]]/sysroot/msvc/Windows Kits/10/Include/10.0.26100.0/um"
// INC: "-internal-isystem" "[[ROOT]]/sysroot/msvc/Windows Kits/10/Include/10.0.26100.0/winrt"
// INC: "-internal-isystem" "[[ROOT]]/include"

// INCLUDE, EXTERNAL_INCLUDE or LIB set by the user take precedence: they are
// used alone and the portable sysroot is not, so headers and libraries from
// two CRT/SDK installations are never mixed.
// RUN: env INCLUDE=/env/include EXTERNAL_INCLUDE=/env/external %t/bin/clang \
// RUN:   -no-canonical-prefixes --target=x86_64-pc-windows-msvc -### -c %s 2>&1 \
// RUN:   | FileCheck --check-prefix=ENVINC %s
// ENVINC: "-internal-isystem" "/env/include"
// ENVINC-SAME: "-internal-isystem" "/env/external"
// ENVINC-NOT: sysroot/msvc
// RUN: env LIB=/env/lib %t/bin/clang -no-canonical-prefixes \
// RUN:   --target=x86_64-pc-windows-msvc -### -c %s 2>&1 \
// RUN:   | FileCheck --check-prefix=NOPORT %s
// An empty variable does not count as set.
// RUN: env INCLUDE= LIB= %t/bin/clang -no-canonical-prefixes \
// RUN:   --target=x86_64-pc-windows-msvc -### -c %s 2>&1 \
// RUN:   | FileCheck --check-prefix=INC -DROOT=%t %s

// Same for clang-cl.
// RUN: %t/bin/clang-cl -no-canonical-prefixes --target=x86_64-pc-windows-msvc \
// RUN:   -### -c -- %s 2>&1 | FileCheck --check-prefix=INC -DROOT=%t %s

// Linking defaults to lld-link with the portable library paths.
// RUN: %t/bin/clang -no-canonical-prefixes \
// RUN:   --target=x86_64-pc-windows-msvc -### %s 2>&1 \
// RUN:   | FileCheck --check-prefix=LINK -DROOT=%t %s
// LINK: "{{[^"]*}}lld-link{{(.exe)?}}"
// LINK-SAME: "-libpath:[[ROOT]]/sysroot/msvc/VC/Tools/MSVC/14.44.35207/lib/x64"
// LINK-SAME: "-libpath:[[ROOT]]/sysroot/msvc/Windows Kits/10/Lib/10.0.26100.0/ucrt/x64"
// LINK-SAME: "-libpath:[[ROOT]]/sysroot/msvc/Windows Kits/10/Lib/10.0.26100.0/um/x64"
// LINK-SAME: "-libpath:[[ROOT]]/lib"
// LINK-SAME: "-lldignoreenv"

// With LIB set, lld-link is still the default linker, but it searches LIB
// itself: no portable library paths and no -lldignoreenv.
// RUN: env LIB=/env/lib %t/bin/clang -no-canonical-prefixes \
// RUN:   --target=x86_64-pc-windows-msvc -### %s 2>&1 \
// RUN:   | FileCheck --check-prefix=ENVLINK --implicit-check-not=sysroot/msvc \
// RUN:     --implicit-check-not=-lldignoreenv %s
// ENVLINK: "{{[^"]*}}lld-link{{(.exe)?}}"
// ENVLINK-SAME: "-portablesysroot:no"

// Explicit -L directories are searched before <prefix>/lib.
// RUN: %t/bin/clang -no-canonical-prefixes --target=x86_64-pc-windows-msvc \
// RUN:   -L%t/user -### %s 2>&1 | FileCheck --check-prefix=LORDER -DROOT=%t %s
// LORDER: "-libpath:[[ROOT]]/user" "-libpath:[[ROOT]]/lib"

// Like cl, no Windows import libraries beyond the CRT are added implicitly.
// RUN: %t/bin/clang -no-canonical-prefixes --target=x86_64-pc-windows-msvc \
// RUN:   -### %s 2>&1 | FileCheck --check-prefix=NODEFLIBS %s
// NODEFLIBS-NOT: "-defaultlib:user32"

// LTO needs no -fuse-ld=lld: the portable default linker is lld-link.
// RUN: %t/bin/clang -no-canonical-prefixes --target=x86_64-pc-windows-msvc \
// RUN:   -flto=thin -### %s 2>&1 | FileCheck --check-prefix=LTO %s
// RUN: %t/bin/clang-cl -no-canonical-prefixes --target=x86_64-pc-windows-msvc \
// RUN:   -flto=thin -### -- %s 2>&1 | FileCheck --check-prefix=LTO %s
// LTO-NOT: error:
// LTO: lld-link{{(.exe)?}}"

// Explicit choices win over the portable sysroot.
// RUN: %t/bin/clang -no-canonical-prefixes --target=x86_64-pc-windows-msvc \
// RUN:   --sysroot=%t/other -### %s 2>&1 | FileCheck --check-prefix=NOPORT %s
// RUN: %t/bin/clang-cl -no-canonical-prefixes --target=x86_64-pc-windows-msvc \
// RUN:   /winsysroot %t/other -### -- %s 2>&1 | FileCheck --check-prefix=NOPORT %s
// NOPORT-NOT: sysroot/msvc

// RUN: %t/bin/clang -no-canonical-prefixes --target=x86_64-pc-windows-msvc \
// RUN:   -nostdinc -### -c %s 2>&1 | FileCheck --check-prefix=NOSTDINC %s
// NOSTDINC-NOT: "-internal-isystem"

// RUN: %t/bin/clang -no-canonical-prefixes --target=x86_64-pc-windows-msvc \
// RUN:   -nostdlib -### %s 2>&1 | FileCheck --check-prefix=NOSTDLIB -DROOT=%t %s
// NOSTDLIB-NOT: "-libpath:[[ROOT]]/lib"
// NOSTDLIB-NOT: "-defaultlib:libcmt"

// Linker style selection.
// RUN: %t/bin/clang -no-canonical-prefixes --target=x86_64-pc-windows-msvc \
// RUN:   -Wl,--gc-sections -lfoo -### %s 2>&1 \
// RUN:   | FileCheck --check-prefix=GNU -DROOT=%t %s
// RUN: %t/bin/clang -no-canonical-prefixes --target=x86_64-pc-windows-msvc \
// RUN:   -fuse-ld=lld -Wl,--gc-sections -lfoo -### %s 2>&1 \
// RUN:   | FileCheck --check-prefix=GNU -DROOT=%t %s
// GNU: "{{[^"]*}}ld.lld{{(.exe)?}}" "-m" "i386pep" "--msvc-coff" "-o" "a.exe"
// GNU-SAME: "-Xlink=-defaultlib:libcmt"
// GNU-SAME: "-L[[ROOT]]/sysroot/msvc/VC/Tools/MSVC/14.44.35207/lib/x64"
// GNU-SAME: "-L[[ROOT]]/lib"
// GNU-SAME: "-Xlink=-lldignoreenv"
// GNU-SAME: "--gc-sections"
// GNU-SAME: "-lfoo"
// GNU-NOT: lld-link

// RUN: %t/bin/clang -no-canonical-prefixes --target=x86_64-pc-windows-msvc \
// RUN:   -fuse-ld=ld.lld -shared -g -o %t/foo.dll -### %s 2>&1 \
// RUN:   | FileCheck --check-prefix=FORCEGNU %s
// FORCEGNU: ld.lld{{(.exe)?}}" "-m" "i386pep" "--msvc-coff" "-o" "{{.*}}foo.dll"
// FORCEGNU-SAME: "--pdb="
// FORCEGNU-SAME: "--shared"
// FORCEGNU-SAME: "--out-implib={{.*}}foo.lib"

// RUN: %t/bin/clang -no-canonical-prefixes --target=x86_64-pc-windows-msvc \
// RUN:   -fuse-ld=lld-link -Wl,--gc-sections -### %s 2>&1 \
// RUN:   | FileCheck --check-prefix=FORCEMSVC %s
// FORCEMSVC: lld-link{{(.exe)?}}"
// FORCEMSVC-SAME: "--gc-sections"

// MSVC style /options in -Wl are wrapped for lld-link in GNU style.
// RUN: %t/bin/clang -no-canonical-prefixes --target=i686-pc-windows-msvc \
// RUN:   -fuse-ld=ld.lld -Wl,/subsystem:windows -### %s 2>&1 \
// RUN:   | FileCheck --check-prefix=WRAP %s
// WRAP: "-m" "i386pe" "--msvc-coff"
// WRAP-SAME: "-Xlink=/subsystem:windows"

// Dash-prefixed lld-link options are wrapped too; GNU -l: and -L keep their
// meaning.
// RUN: %t/bin/clang -no-canonical-prefixes --target=x86_64-pc-windows-msvc \
// RUN:   -fuse-ld=lld -Wl,--gc-sections,-pdb:foo.pdb,-nologo,-l:libx.a,-LC:/lib \
// RUN:   -### %s 2>&1 | FileCheck --check-prefix=DASH %s
// DASH: "--msvc-coff"
// DASH-SAME: "--gc-sections" "-Xlink=-pdb:foo.pdb" "-Xlink=-nologo" "-l:libx.a" "-LC:/lib"

// clang-cl does not switch implicitly.
// RUN: %t/bin/clang-cl -no-canonical-prefixes --target=x86_64-pc-windows-msvc \
// RUN:   -Xlinker --gc-sections -### -- %s 2>&1 | FileCheck --check-prefix=CL %s
// CL: lld-link{{(.exe)?}}"
// CL-NOT: --msvc-coff

// Other targets are unaffected by the portable sysroot.
// RUN: %t/bin/clang -no-canonical-prefixes --target=x86_64-linux-gnu \
// RUN:   -### %s 2>&1 | FileCheck --check-prefix=OTHER %s
// RUN: %t/bin/clang -no-canonical-prefixes --target=x86_64-w64-mingw32 \
// RUN:   -### %s 2>&1 | FileCheck --check-prefix=OTHER %s
// RUN: %t/bin/clang -no-canonical-prefixes --target=aarch64-apple-darwin \
// RUN:   -### %s 2>&1 | FileCheck --check-prefix=OTHER %s
// OTHER-NOT: sysroot/msvc
// OTHER-NOT: --msvc-coff
// OTHER-NOT: lld-link

// An existing but empty sysroot/msvc is diagnosed.
// RUN: rm -rf %t.empty && mkdir -p %t.empty/bin %t.empty/sysroot/msvc
// RUN: ln -s %clang %t.empty/bin/clang
// RUN: %t.empty/bin/clang -no-canonical-prefixes \
// RUN:   --target=x86_64-pc-windows-msvc -### -c %s 2>&1 \
// RUN:   | FileCheck --check-prefix=EMPTY %s
// EMPTY: warning: portable sysroot directory '{{.*}}sysroot/msvc' exists but does not contain an MSVC CRT and Windows SDK

// Outside the portable layout, LTO still requires an LLD linker.
// RUN: not %clang --target=x86_64-pc-windows-msvc -fuse-ld=link -flto \
// RUN:   -### %s 2>&1 | FileCheck --check-prefix=LTO-LINK %s
// LTO-LINK: error: LTO requires -fuse-ld=lld

// Outside the portable layout, -fuse-ld=lld still selects the style by flags.
// RUN: %clang --target=x86_64-pc-windows-msvc -fuse-ld=lld -### %s 2>&1 \
// RUN:   | FileCheck --check-prefix=PLAIN-MSVC %s
// PLAIN-MSVC: lld-link{{(.exe)?}}"
// PLAIN-MSVC-NOT: -lldignoreenv
// RUN: %clang --target=x86_64-pc-windows-msvc -fuse-ld=lld -Wl,--gc-sections \
// RUN:   -### %s 2>&1 | FileCheck --check-prefix=PLAIN-GNU %s
// PLAIN-GNU: ld.lld{{(.exe)?}}" "-m" "i386pep" "--msvc-coff"

// The driver passes its own library paths, so lld-link is told not to add
// <prefix>/sysroot/msvc again (also when the user picked another sysroot).
// RUN: %t/bin/clang -no-canonical-prefixes --target=x86_64-pc-windows-msvc \
// RUN:   -### %s 2>&1 | FileCheck --check-prefix=NOIMPLICIT %s
// RUN: %t/bin/clang-cl -no-canonical-prefixes --target=x86_64-pc-windows-msvc \
// RUN:   -fuse-ld=lld /winsysroot %t/other -### -- %s 2>&1 \
// RUN:   | FileCheck --check-prefix=NOIMPLICIT %s
// NOIMPLICIT: lld-link{{(.exe)?}}"
// NOIMPLICIT-SAME: "-portablesysroot:no"
// RUN: %t/bin/clang -no-canonical-prefixes --target=x86_64-pc-windows-msvc \
// RUN:   -Wl,--gc-sections -### %s 2>&1 | FileCheck --check-prefix=NOIMPLICIT-GNU %s
// NOIMPLICIT-GNU: "--msvc-coff"
// NOIMPLICIT-GNU-SAME: "-Xlink=-portablesysroot:no"
// RUN: %clang --target=x86_64-pc-windows-msvc -fuse-ld=lld -### %s 2>&1 \
// RUN:   | FileCheck --check-prefix=PLAIN-NOIMPLICIT %s
// PLAIN-NOIMPLICIT-NOT: -portablesysroot

// -ffat-lto-objects / -fno-fat-lto-objects at link time select whether the
// linker uses the bitcode in fat LTO objects; otherwise its default applies.
// RUN: %t/bin/clang -no-canonical-prefixes --target=x86_64-pc-windows-msvc \
// RUN:   -flto -ffat-lto-objects -### %s 2>&1 | FileCheck --check-prefix=FAT %s
// FAT: lld-link{{(.exe)?}}"
// FAT-SAME: "-fat-lto-objects"
// RUN: %t/bin/clang -no-canonical-prefixes --target=x86_64-pc-windows-msvc \
// RUN:   -ffat-lto-objects -fno-fat-lto-objects -### %s 2>&1 \
// RUN:   | FileCheck --check-prefix=NOFAT %s
// NOFAT: lld-link{{(.exe)?}}"
// NOFAT-SAME: "-fat-lto-objects:no"
// RUN: %t/bin/clang -no-canonical-prefixes --target=x86_64-pc-windows-msvc \
// RUN:   -### %s 2>&1 | FileCheck --check-prefix=FATDEFAULT %s
// FATDEFAULT-NOT: fat-lto-objects
// RUN: %t/bin/clang -no-canonical-prefixes --target=x86_64-pc-windows-msvc \
// RUN:   -ffat-lto-objects -Wl,--gc-sections -### %s 2>&1 \
// RUN:   | FileCheck --check-prefix=FAT-GNU %s
// RUN: %t/bin/clang -no-canonical-prefixes --target=x86_64-pc-windows-msvc \
// RUN:   -fno-fat-lto-objects -Wl,--gc-sections -### %s 2>&1 \
// RUN:   | FileCheck --check-prefix=NOFAT-GNU %s
// FAT-GNU: "--msvc-coff"
// FAT-GNU-SAME: "--fat-lto-objects"
// NOFAT-GNU: "--msvc-coff"
// NOFAT-GNU-SAME: "--no-fat-lto-objects"

// A bare .obj or .lib name that is not in the current directory is left to
// the linker's library search (e.g. setargv.obj from the CRT), like clang-cl.
// RUN: cd %t && %t/bin/clang -no-canonical-prefixes \
// RUN:   --target=x86_64-pc-windows-msvc setargv.obj ole32.lib -### %s 2>&1 \
// RUN:   | FileCheck --check-prefix=BAREOBJ %s
// BAREOBJ-NOT: error:
// BAREOBJ: lld-link{{(.exe)?}}"
// BAREOBJ-SAME: "setargv.obj" "ole32.lib"
// Paths with a directory, and other targets, are still checked.
// RUN: cd %t && not %t/bin/clang -no-canonical-prefixes \
// RUN:   --target=x86_64-pc-windows-msvc sub/setargv.obj -### %s 2>&1 \
// RUN:   | FileCheck --check-prefix=MISSING %s
// RUN: cd %t && not %clang --target=x86_64-linux-gnu setargv.obj -### %s 2>&1 \
// RUN:   | FileCheck --check-prefix=MISSING %s
// MISSING: error: no such file or directory: '{{.*}}setargv.obj'
