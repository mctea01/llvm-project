; RUN: llvm-ml64 /DUSE_NOTPUBLIC %s /Fo %t.obj
; RUN: llvm-readobj --symbols %t.obj | FileCheck %s --check-prefix=NOTPUBLIC
; RUN: llvm-ml64 /Cu %s /Fo %t.upper.obj
; RUN: llvm-readobj --symbols %t.upper.obj | FileCheck %s --check-prefix=ALL
; RUN: llvm-ml64 /Cx %s /Fo %t.cx.obj
; RUN: llvm-readobj --symbols %t.cx.obj | FileCheck %s --check-prefix=NOTPUBLIC

; The source's own OPTION CASEMAP is chosen with a text macro, so that the
; command line decides when it is not defined.
ifdef USE_NOTPUBLIC
option casemap:notpublic
endif

extrn ExitProcess:proc
.data
Counter dd 0
.code
Main proc
  inc counter
  inc COUNTER
  call exitprocess
  ret
Main endp
public main
end

; NOTPUBLIC: Name: Counter
; NOTPUBLIC: Name: Main
; NOTPUBLIC: Name: ExitProcess
; NOTPUBLIC-NOT: Name: {{counter|COUNTER|exitprocess|main}}{{$}}

; ALL: Name: COUNTER
; ALL: Name: MAIN
; ALL: Name: EXITPROCESS
