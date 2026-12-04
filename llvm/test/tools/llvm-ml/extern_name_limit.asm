; RUN: llvm-ml -c /H 12 %s /Fo %t.obj
; RUN: llvm-readobj --symbols %t.obj | FileCheck %s
; RUN: not llvm-ml -c /H 0 %s /Fo %t.obj 2>&1 | FileCheck %s --check-prefix=ERR

; CHECK: Name: localnamethatislong
; CHECK: StorageClass: Static
; CHECK: Name: _averyveryve
; CHECK: StorageClass: External
; ERR: error: invalid /H value '0'

.386
.model flat, c
averyveryverylongexternalname proto
.code
localnamethatislong:
  call averyveryverylongexternalname
  ret
end
