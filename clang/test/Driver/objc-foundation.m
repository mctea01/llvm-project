// -fobjc-foundation= selects the class library and its sysroot.  The GNUstep
// one has more tests in gnustep-sysroot.m and gnustep-sysroot-msvc.m.

// RUN: rm -rf %t && mkdir -p %t/bin
// RUN: mkdir -p %t/sysroot/gnustep/include/objc %t/sysroot/objc-swift/include/objc
// RUN: touch %t/sysroot/gnustep/include/objc/runtime.h %t/sysroot/objc-swift/include/objc/runtime.h
// RUN: mkdir -p %t/sysroot/gnustep/include/x86_64-unknown-linux-gnu %t/sysroot/gnustep/lib/x86_64-unknown-linux-gnu
// RUN: touch %t/sysroot/gnustep/lib/x86_64-unknown-linux-gnu/libobjc.so
// The Swift one has no headers that differ between targets.
// RUN: mkdir -p %t/sysroot/objc-swift/lib/x86_64-unknown-linux-gnu
// RUN: touch %t/sysroot/objc-swift/lib/x86_64-unknown-linux-gnu/libobjc.so
// RUN: mkdir -p %t/sysroot/objc-swift/lib/x86_64-pc-windows-msvc/mt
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

// Swift: libobjc2's ABI and blocks, and the Blocks runtime of Swift, but
// nothing of GNUstep.
// RUN: %{clang} -fobjc-foundation=swift -### %s 2>&1 | FileCheck --check-prefix=SWIFT --implicit-check-not=GNUSTEP --implicit-check-not=gnustep-base %s
// SWIFT: "-cc1"
// SWIFT-SAME: "-internal-isystem" "{{[^"]*}}sysroot{{/|\\\\}}objc-swift{{/|\\\\}}include"
// SWIFT-SAME: "-fblocks"
// SWIFT-SAME: "-fobjc-runtime=gnustep-2.2"
// SWIFT: "-L{{[^"]*}}sysroot{{/|\\\\}}objc-swift{{/|\\\\}}lib{{/|\\\\}}x86_64-unknown-linux-gnu"
// SWIFT-SAME: "--push-state" "--no-as-needed" "-lObjCFoundation" "--pop-state" "-lobjc" "-lBlocksRuntime"
// Headers for one target are used when they are there.
// RUN: mkdir -p %t/sysroot/objc-swift/include/x86_64-unknown-linux-gnu
// RUN: %{clang} -fobjc-foundation=swift -### -c %s 2>&1 | FileCheck --check-prefix=ARCHINC %s
// ARCHINC: "-internal-isystem" "{{[^"]*}}objc-swift{{/|\\\\}}include{{/|\\\\}}x86_64-unknown-linux-gnu" "-internal-isystem" "{{[^"]*}}objc-swift{{/|\\\\}}include"

// Objects need -fobjc-link-runtime; C sources take the option quietly.
// RUN: %{clang} -fobjc-foundation=swift -### %t/a.o 2>&1 | FileCheck --check-prefix=NOLIB --implicit-check-not=warning: %s
// RUN: %{clang} -fobjc-foundation=swift -### -x c %s 2>&1 | FileCheck --check-prefix=NOLIB --implicit-check-not=warning: %s
// NOLIB-NOT: "-lobjc"
// RUN: %{clang} -fobjc-foundation=swift -fobjc-link-runtime -### %t/a.o 2>&1 | FileCheck --check-prefix=LINK %s
// LINK: "--push-state" "--no-as-needed" "-lObjCFoundation" "--pop-state" "-lobjc" "-lBlocksRuntime"

// Statically: whole archives, what libObjCFoundation.deps lists, and the C++
// library.
// RUN: printf '%%s\n' -lswiftCore '# x' -lm > %t/sysroot/objc-swift/lib/x86_64-unknown-linux-gnu/libObjCFoundation.deps
// RUN: %{clang} -fobjc-foundation=swift -static-libobjc -### %s 2>&1 | FileCheck --check-prefix=STATIC --implicit-check-not=ffi --implicit-check-not=BlocksRuntime %s
// RUN: %{clang} -fobjc-foundation=swift -static-pie -### %s 2>&1 | FileCheck --check-prefix=STATIC --implicit-check-not=ffi %s
// STATIC: "--whole-archive" "{{[^"]*}}libObjCFoundation.a" "{{[^"]*}}libobjc.a" "--no-whole-archive" "-lswiftCore" "-lm" "-l{{(std)?}}c++"

// MSVC targets: the CRT chooses the directory.
// RUN: %{clang} --target=x86_64-pc-windows-msvc -fobjc-foundation=swift -### %s 2>&1 | FileCheck --check-prefixes=MSVC,MT --implicit-check-not=GNUSTEP %s
// RUN: %clang_cl /clang:-ccc-install-dir /clang:%t/bin --target=x86_64-pc-windows-msvc -fuse-ld=lld -fobjc-foundation=swift /MD -### -- %s 2>&1 | FileCheck --check-prefixes=MSVC,MD --implicit-check-not=GNUSTEP %s
// MSVC: "-cc1"
// MSVC-NOT: "-DOBJC_STATIC"
// MSVC: "-include:NSLog"
// MT-SAME: "{{[^"]*}}x86_64-pc-windows-msvc{{/|\\\\}}mt{{/|\\\\}}ObjCFoundation.lib" "{{[^"]*}}mt{{/|\\\\}}objc.lib" "{{[^"]*}}mt{{/|\\\\}}BlocksRuntime.lib"
// MD-SAME: "{{[^"]*}}x86_64-pc-windows-msvc{{/|\\\\}}ObjCFoundation.lib" "{{[^"]*}}x86_64-pc-windows-msvc{{/|\\\\}}objc.lib" "{{[^"]*}}x86_64-pc-windows-msvc{{/|\\\\}}BlocksRuntime.lib"
// RUN: %{clang} --target=x86_64-pc-windows-msvc -fobjc-foundation=swift -static-libobjc -### %s 2>&1 | FileCheck --check-prefix=MSVCST --implicit-check-not=ffi %s
// MSVCST: "-cc1"
// MSVCST-SAME: "-DOBJC_STATIC"
// MSVCST-SAME: "-static-libclosure"
// MSVCST: "-wholearchive:{{[^"]*}}libObjCFoundation.lib" "-wholearchive:{{[^"]*}}libobjc.lib"

// The directory can have the usual vendor, and MSVC targets no version.
// RUN: %{clang} --target=x86_64-unknown-windows-msvc -fobjc-foundation=swift -### %s 2>&1 | FileCheck --check-prefixes=MSVC,MT %s
// RUN: %{clang} --target=x86_64-pc-windows-msvc19.40.33807 -fobjc-foundation=swift -### %s 2>&1 | FileCheck --check-prefixes=MSVC,MT %s
// RUN: %{clang} --target=x86_64-pc-linux-gnu -### %s 2>&1 | FileCheck --check-prefix=GNUSTEP --implicit-check-not=warning: %s
// Its own spelling comes first.
// RUN: mkdir -p %t/sysroot/objc-swift/lib/x86_64-unknown-windows-msvc/mt
// RUN: touch %t/sysroot/objc-swift/lib/x86_64-unknown-windows-msvc/mt/objc.lib
// RUN: %{clang} --target=x86_64-unknown-windows-msvc -fobjc-foundation=swift -### %s 2>&1 | FileCheck --check-prefix=OWN %s
// OWN: "{{[^"]*}}x86_64-unknown-windows-msvc{{/|\\\\}}mt{{/|\\\\}}objc.lib"

// A library that was asked for has to be there: not for the target, no such
// sysroot, on Darwin, and no such name.  Each is reported once.
// RUN: not %{clang} --target=aarch64-unknown-linux-gnu -fobjc-foundation=swift -### %s 2>&1 | FileCheck --check-prefix=NOTGT --implicit-check-not=error: %s
// NOTGT: error: no Objective-C class library for '-fobjc-foundation=swift' and target 'aarch64-unknown-linux-gnu' in '{{.*}}objc-swift'
// RUN: not %{clang} --target=aarch64-unknown-linux-gnu -fobjc-foundation=swift -fobjc-link-runtime -### %t/a.o 2>&1 | FileCheck --check-prefix=NOTGT --implicit-check-not=error: %s
// RUN: not %clang -ccc-install-dir %t/none/bin --target=%{triple} -fobjc-foundation=gnustep -### %s 2>&1 | FileCheck --check-prefix=NOROOT --implicit-check-not=error: %s
// NOROOT: error: no Objective-C class library for '-fobjc-foundation=gnustep' and target 'x86_64-unknown-linux-gnu' in '{{.*}}none{{/|\\\\}}sysroot{{/|\\\\}}gnustep'
// RUN: not %{clang} --target=x86_64-apple-macosx -fobjc-foundation=swift -### -c %s 2>&1 | FileCheck --check-prefix=DARWIN --implicit-check-not=error: %s
// DARWIN: error: unsupported option '-fobjc-foundation=swift' for target 'x86_64-apple-macosx{{.*}}'
// Targets with a linker job that doesn't add the libraries: an error, or the
// warning for a sysroot that is not used.
// RUN: mkdir -p %t/sysroot/gnustep/include/x86_64-unknown-freebsd14 %t/sysroot/gnustep/lib/x86_64-unknown-freebsd14
// RUN: touch %t/sysroot/gnustep/lib/x86_64-unknown-freebsd14/libobjc.so
// RUN: not %{clang} --target=x86_64-unknown-freebsd14 -fobjc-foundation=gnustep -### %s 2>&1 | FileCheck --check-prefix=BSD --implicit-check-not=error: %s
// RUN: not %{clang} --target=x86_64-unknown-freebsd14 -fobjc-foundation=gnustep -fobjc-link-runtime -### %s 2>&1 | FileCheck --check-prefix=BSD --implicit-check-not=error: %s
// RUN: not %{clang} --target=x86_64-unknown-freebsd14 -fobjc-foundation=gnustep -fobjc-link-runtime -### %t/a.o 2>&1 | FileCheck --check-prefix=BSD --implicit-check-not=error: %s
// BSD: error: unsupported option '-fobjc-foundation=gnustep' for target 'x86_64-unknown-freebsd14'
// RUN: %{clang} --target=x86_64-unknown-freebsd14 -### %s 2>&1 | FileCheck --check-prefix=BSDWARN %s
// BSDWARN: warning: GNUstep sysroot '{{.*}}' has no headers or libraries for target 'x86_64-unknown-freebsd14'; it is not used
// BSDWARN: "-cc1"
// BSDWARN-NOT: sysroot
// Another runtime or ABI: an error with the option, and otherwise what it was
// without a sysroot.
// RUN: not %{clang} -fobjc-foundation=swift -fobjc-runtime=gcc -### %s 2>&1 | FileCheck --check-prefix=RUNTIME --implicit-check-not=error: %s
// RUN: not %{clang} -fobjc-foundation=swift -fobjc-runtime=gcc -fobjc-link-runtime -### %t/a.o 2>&1 | FileCheck --check-prefix=RUNTIME --implicit-check-not=error: %s
// RUNTIME: error: invalid argument '-fobjc-foundation=swift' not allowed with '-fobjc-runtime=gcc'
// RUN: not %{clang} -fobjc-foundation=gnustep -fno-objc-nonfragile-abi -### %s 2>&1 | FileCheck --check-prefix=FRAGILE --implicit-check-not=error: %s
// FRAGILE: error: invalid argument '-fobjc-foundation=gnustep' not allowed with '-fno-objc-nonfragile-abi'
// RUN: not %{clang} -fobjc-foundation=gnustep -fobjc-abi-version=1 -### %s 2>&1 | FileCheck --check-prefix=ABI1 --implicit-check-not=error: %s
// ABI1: error: invalid argument '-fobjc-foundation=gnustep' not allowed with '-fobjc-abi-version=1'
// RUN: %{clang} -fobjc-runtime=gcc -### %s 2>&1 | FileCheck --check-prefix=NONE --implicit-check-not=warning: %s
// RUN: %{clang} -fobjc-foundation=none -fobjc-runtime=gcc -### %s 2>&1 | FileCheck --check-prefix=NONE --implicit-check-not=warning: %s
// A wrong name is one for C and objects too.
// RUN: not %{clang} -fobjc-foundation=cocoa -### -c -x c %s 2>&1 | FileCheck --check-prefix=BAD --implicit-check-not=error: %s
// RUN: not %{clang} -fobjc-foundation=cocoa -### %t/a.o 2>&1 | FileCheck --check-prefix=BAD --implicit-check-not=error: %s
// RUN: not %{clang} -fobjc-foundation=cocoa -### %s 2>&1 | FileCheck --check-prefix=BAD --implicit-check-not=error: %s
// BAD: error: invalid value 'cocoa' in '-fobjc-foundation=cocoa'
