// -fobjc-foundation= selects the class library and its sysroot.  The GNUstep
// one has more tests in gnustep-sysroot.m and gnustep-sysroot-msvc.m.

// RUN: rm -rf %t && mkdir -p %t/bin
// RUN: mkdir -p %t/sysroot/gnustep/include/objc %t/sysroot/objc-swift/include/objc
// RUN: touch %t/sysroot/gnustep/include/objc/runtime.h %t/sysroot/objc-swift/include/objc/runtime.h
// RUN: mkdir -p %t/sysroot/gnustep/include/x86_64-unknown-linux-gnu %t/sysroot/gnustep/lib/x86_64-unknown-linux-gnu
// RUN: touch %t/sysroot/gnustep/lib/x86_64-unknown-linux-gnu/libobjc.so
// RUN: mkdir -p %t/sysroot/objc-swift/include/x86_64-unknown-linux-gnu %t/sysroot/objc-swift/lib/x86_64-unknown-linux-gnu
// RUN: touch %t/sysroot/objc-swift/lib/x86_64-unknown-linux-gnu/libobjc.so
// RUN: mkdir -p %t/sysroot/objc-swift/include/x86_64-pc-windows-msvc %t/sysroot/objc-swift/lib/x86_64-pc-windows-msvc/mt
// RUN: touch %t/sysroot/objc-swift/lib/x86_64-pc-windows-msvc/objc.lib %t/sysroot/objc-swift/lib/x86_64-pc-windows-msvc/mt/objc.lib
// RUN: touch %t/a.o

// DEFINE: %{triple} = x86_64-unknown-linux-gnu
// DEFINE: %{clang} = %clang -ccc-install-dir %t/bin --target=%{triple} -fuse-ld=lld

// The default is GNUstep, the last option wins, and -no-gnustep-sysroot is
// another name for "none".
// RUN: %{clang} -### %s 2>&1 | FileCheck --check-prefix=GNUSTEP %s
// RUN: %{clang} -fobjc-foundation=swift -fobjc-foundation=gnustep -### %s 2>&1 | FileCheck --check-prefix=GNUSTEP %s
// RUN: %{clang} -no-gnustep-sysroot -fobjc-foundation=gnustep -### %s 2>&1 | FileCheck --check-prefix=GNUSTEP %s
// GNUSTEP: "-cc1"
// GNUSTEP-SAME: "-DGNUSTEP"
// GNUSTEP-SAME: "-internal-isystem" "{{[^"]*}}sysroot{{/|\\\\}}gnustep{{/|\\\\}}include"
// GNUSTEP: "--push-state" "--no-as-needed" "-lgnustep-base" "--pop-state" "-lobjc"
// RUN: %{clang} -fobjc-foundation=none -### %s 2>&1 | FileCheck --check-prefix=NONE --implicit-check-not=warning: %s
// RUN: %{clang} -fobjc-foundation=swift -no-gnustep-sysroot -### %s 2>&1 | FileCheck --check-prefix=NONE --implicit-check-not=warning: %s
// NONE: "-cc1"
// NONE-NOT: {{sysroot(/|\\\\)(gnustep|objc-swift)}}
// NONE-NOT: "-lobjc"

// Swift: libobjc2's ABI and blocks, but nothing of GNUstep.
// RUN: %{clang} -fobjc-foundation=swift -### %s 2>&1 | FileCheck --check-prefix=SWIFT --implicit-check-not=GNUSTEP --implicit-check-not=gnustep-base %s
// SWIFT: "-cc1"
// SWIFT-SAME: "-internal-isystem" "{{[^"]*}}sysroot{{/|\\\\}}objc-swift{{/|\\\\}}include{{/|\\\\}}x86_64-unknown-linux-gnu"
// SWIFT-SAME: "-internal-isystem" "{{[^"]*}}sysroot{{/|\\\\}}objc-swift{{/|\\\\}}include"
// SWIFT-SAME: "-fblocks"
// SWIFT-SAME: "-fobjc-runtime=gnustep-2.2"
// SWIFT: "-L{{[^"]*}}sysroot{{/|\\\\}}objc-swift{{/|\\\\}}lib{{/|\\\\}}x86_64-unknown-linux-gnu"
// SWIFT-SAME: "--push-state" "--no-as-needed" "-lObjCFoundation" "--pop-state" "-lobjc"

// Objects need -fobjc-link-runtime; C sources take the option quietly.
// RUN: %{clang} -fobjc-foundation=swift -### %t/a.o 2>&1 | FileCheck --check-prefix=NOLIB --implicit-check-not=warning: %s
// RUN: %{clang} -fobjc-foundation=swift -### -x c %s 2>&1 | FileCheck --check-prefix=NOLIB --implicit-check-not=warning: %s
// NOLIB-NOT: "-lobjc"
// RUN: %{clang} -fobjc-foundation=swift -fobjc-link-runtime -### %t/a.o 2>&1 | FileCheck --check-prefix=LINK %s
// LINK: "--push-state" "--no-as-needed" "-lObjCFoundation" "--pop-state" "-lobjc"

// Statically: whole archives, what libObjCFoundation.deps lists, and the C++
// library.
// RUN: printf '%%s\n' -lswiftCore '# x' -lm > %t/sysroot/objc-swift/lib/x86_64-unknown-linux-gnu/libObjCFoundation.deps
// RUN: %{clang} -fobjc-foundation=swift -static-libobjc -### %s 2>&1 | FileCheck --check-prefix=STATIC --implicit-check-not=ffi %s
// STATIC: "--whole-archive" "{{[^"]*}}libObjCFoundation.a" "{{[^"]*}}libobjc.a" "--no-whole-archive" "-lswiftCore" "-lm" "-l{{(std)?}}c++"

// MSVC targets: the CRT chooses the directory.
// RUN: %{clang} --target=x86_64-pc-windows-msvc -fobjc-foundation=swift -### %s 2>&1 | FileCheck --check-prefixes=MSVC,MT --implicit-check-not=GNUSTEP %s
// RUN: %clang_cl /clang:-ccc-install-dir /clang:%t/bin --target=x86_64-pc-windows-msvc -fuse-ld=lld -fobjc-foundation=swift /MD -### -- %s 2>&1 | FileCheck --check-prefixes=MSVC,MD --implicit-check-not=GNUSTEP %s
// MSVC: "-cc1"
// MSVC-NOT: "-DOBJC_STATIC"
// MSVC: "-include:NSLog"
// MT-SAME: "{{[^"]*}}x86_64-pc-windows-msvc{{/|\\\\}}mt{{/|\\\\}}ObjCFoundation.lib" "{{[^"]*}}mt{{/|\\\\}}objc.lib"
// MD-SAME: "{{[^"]*}}x86_64-pc-windows-msvc{{/|\\\\}}ObjCFoundation.lib" "{{[^"]*}}x86_64-pc-windows-msvc{{/|\\\\}}objc.lib"
// RUN: %{clang} --target=x86_64-pc-windows-msvc -fobjc-foundation=swift -static-libobjc -### %s 2>&1 | FileCheck --check-prefix=MSVCST --implicit-check-not=ffi %s
// MSVCST: "-cc1"
// MSVCST-SAME: "-DOBJC_STATIC"
// MSVCST-SAME: "-static-libclosure"
// MSVCST: "-wholearchive:{{[^"]*}}libObjCFoundation.lib" "-wholearchive:{{[^"]*}}libobjc.lib"

// A library that was asked for has to be there: not for the target, no such
// sysroot, on Darwin, and no such name.  Each is reported once.
// RUN: not %{clang} --target=aarch64-unknown-linux-gnu -fobjc-foundation=swift -### %s 2>&1 | FileCheck --check-prefix=NOTGT --implicit-check-not=error: %s
// NOTGT: error: no Objective-C class library for '-fobjc-foundation=swift' and target 'aarch64-unknown-linux-gnu' in '{{.*}}objc-swift'
// RUN: not %{clang} --target=aarch64-unknown-linux-gnu -fobjc-foundation=swift -fobjc-link-runtime -### %t/a.o 2>&1 | FileCheck --check-prefix=NOTGT --implicit-check-not=error: %s
// RUN: not %clang -ccc-install-dir %t/none/bin --target=%{triple} -fobjc-foundation=gnustep -### %s 2>&1 | FileCheck --check-prefix=NOROOT --implicit-check-not=error: %s
// NOROOT: error: no Objective-C class library for '-fobjc-foundation=gnustep' and target 'x86_64-unknown-linux-gnu' in '{{.*}}none{{/|\\\\}}sysroot{{/|\\\\}}gnustep'
// RUN: not %{clang} --target=x86_64-apple-macosx -fobjc-foundation=swift -### -c %s 2>&1 | FileCheck --check-prefix=DARWIN --implicit-check-not=error: %s
// DARWIN: error: unsupported option '-fobjc-foundation=swift' for target 'x86_64-apple-macosx{{.*}}'
// RUN: not %{clang} -fobjc-foundation=cocoa -### %s 2>&1 | FileCheck --check-prefix=BAD --implicit-check-not=error: %s
// BAD: error: invalid value 'cocoa' in '-fobjc-foundation=cocoa'
