# REQUIRES: x86
## When fat LTO objects are used by default or through /ltcg, a fat object whose
## bitcode cannot be read is linked from its native code, with a warning.
## An explicit /fat-lto-objects keeps it an error.

# RUN: llvm-mc -filetype=obj -triple=x86_64-pc-windows-msvc %s -o %t.obj
# RUN: lld-link /ltcg %t.obj /entry:main /out:%t.exe 2>&1 | FileCheck --check-prefix=WARN %s
# RUN: llvm-objdump -d %t.exe | FileCheck --check-prefix=NATIVE %s
# RUN: lld-link /ltcg:incremental %t.obj /entry:main /out:%t2.exe 2>&1 \
# RUN:   | FileCheck --check-prefix=WARN %s
# RUN: env LLD_IN_TEST=1 not lld-link /ltcg /fat-lto-objects %t.obj /entry:main \
# RUN:   /out:%t3.exe 2>&1 | FileCheck --check-prefix=ERR %s
# RUN: lld-link /ltcg /fat-lto-objects:no %t.obj /entry:main /out:%t4.exe 2>&1 \
# RUN:   | count 0

# WARN: warning: {{.*}}.obj: cannot use the bitcode of this fat LTO object, using its native code: Invalid bitcode signature
# NATIVE: movl $0x2a, %eax
# ERR: error:{{.*}} Invalid bitcode signature

.text
.globl main
main:
  movl $42, %eax
  ret

.section .llvm.lto,"ynD"
  .asciz "BC\300\3365\000"
