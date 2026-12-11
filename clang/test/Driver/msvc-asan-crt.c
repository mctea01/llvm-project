// The ASan runtime thunk follows the CRT the objects were compiled for:
// the last /MD, /MDd, /MT, /MTd, overridden by -fms-runtime-lib=.

// RUN: %clang -### --target=x86_64-pc-windows-msvc -fuse-ld=lld -fsanitize=address -fms-runtime-lib=dll %s 2>&1 | FileCheck --check-prefix=DYN %s
// RUN: %clang_cl -### --target=x86_64-pc-windows-msvc -fuse-ld=lld -fsanitize=address /MD %s 2>&1 | FileCheck --check-prefix=DYN %s
// RUN: %clang_cl -### --target=x86_64-pc-windows-msvc -fuse-ld=lld -fsanitize=address /MT /MD %s 2>&1 | FileCheck --check-prefix=DYN %s
// RUN: %clang_cl -### --target=x86_64-pc-windows-msvc -fuse-ld=lld -fsanitize=address /MT -fms-runtime-lib=dll %s 2>&1 | FileCheck --check-prefix=DYN %s
// DYN: "-include:__asan_seh_interceptor"
// DYN: "-wholearchive:{{.*}}clang_rt.asan_dynamic_runtime_thunk{{(-x86_64)?}}.lib"

// RUN: %clang -### --target=x86_64-pc-windows-msvc -fuse-ld=lld -fsanitize=address %s 2>&1 | FileCheck --check-prefix=STATIC %s
// RUN: %clang -### --target=x86_64-pc-windows-msvc -fuse-ld=lld -fsanitize=address -fms-runtime-lib=static %s 2>&1 | FileCheck --check-prefix=STATIC %s
// RUN: %clang_cl -### --target=x86_64-pc-windows-msvc -fuse-ld=lld -fsanitize=address /MD /MT %s 2>&1 | FileCheck --check-prefix=STATIC %s
// RUN: %clang_cl -### --target=x86_64-pc-windows-msvc -fuse-ld=lld -fsanitize=address /MD -fms-runtime-lib=static %s 2>&1 | FileCheck --check-prefix=STATIC %s
// STATIC-NOT: asan_dynamic_runtime_thunk
// STATIC: "-wholearchive:{{.*}}clang_rt.asan_static_runtime_thunk{{(-x86_64)?}}.lib"

// RUN: not %clang -### --target=x86_64-pc-windows-msvc -fsanitize=address -fms-runtime-lib=dll_dbg -c %s 2>&1 | FileCheck --check-prefix=DBG -DOPT=-fms-runtime-lib=dll_dbg %s
// RUN: not %clang -### --target=x86_64-pc-windows-msvc -fsanitize=address -fms-runtime-lib=static_dbg -c %s 2>&1 | FileCheck --check-prefix=DBG -DOPT=-fms-runtime-lib=static_dbg %s
// DBG: error: invalid argument '[[OPT]]' not allowed with '-fsanitize=address'
// DBG: note: AddressSanitizer doesn't support linking with debug runtime libraries yet
