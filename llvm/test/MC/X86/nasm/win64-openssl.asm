; RUN: llvm-mc --nasm -triple x86_64-pc-windows-msvc -filetype=obj -o %t %s
; RUN: llvm-objdump -r -s %t | FileCheck %s
; OpenSSL perlasm style input. Section contents match NASM 2.16.01 apart
; from relocation addends: NASM relocates against the section symbol, MC
; against the label.

default	rel
%define XMMWORD
%define YMMWORD
%define ZMMWORD
section	.text code align=64

EXTERN	OPENSSL_ia32cap_P
global	aesni_encrypt

ALIGN	16
aesni_encrypt:
	mov	QWORD[8+rsp],rdi	;WIN64 prologue
	mov	QWORD[16+rsp],rsi
	mov	rax,rsp
$L$SEH_begin_aesni_encrypt:
	mov	rdi,rcx
	mov	rsi,rdx
DB	243,15,30,250
	movups	xmm2,XMMWORD[rdi]
	mov	eax,DWORD[240+r8]
	movups	xmm0,XMMWORD[r8]
	movups	xmm1,XMMWORD[16+r8]
	lea	r8,[32+r8]
	xorps	xmm2,xmm0
$L$oop_enc1_1:
DB	102,15,56,220,209
	dec	eax
	movups	xmm1,XMMWORD[r8]
	lea	r8,[16+r8]
	jnz	NEAR $L$oop_enc1_1
DB	102,15,56,221,209
	pxor	xmm0,xmm0
	movups	XMMWORD[rsi],xmm2
	mov	r11d,DWORD[((OPENSSL_ia32cap_P+4))]
	lea	r10,[$L$table]
	movdqa	xmm3,XMMWORD[$L$table]
	vmovdqu	ymm0,YMMWORD[64+rsp]
	mov	rdi,QWORD[8+rsp]	;WIN64 epilogue
	mov	rsi,QWORD[16+rsp]
	DB	0F3h,0C3h		;repret
$L$SEH_end_aesni_encrypt:

section	.rdata rdata align=64
ALIGN	64
$L$table:
	DD	0x0c0f0e0d,0x0c0f0e0d,0x0c0f0e0d,0x0c0f0e0d
	DQ	0x0000000000000001,0
DB	65,69,83,32,102,111,114,32,73,110,116,101,108,0
ALIGN	64
EXTERN	__imp_RtlVirtualUnwind

section .text
ALIGN	16
se_handler:
	push	rsi
	push	rdi
	sub	rsp,64
	mov	rax,QWORD[120+r8]
	mov	rsi,QWORD[8+r9]
	mov	r11,QWORD[56+r9]
	mov	r10d,DWORD[r11]
	lea	r10,[r10*1+rsi]
	cmp	rbx,r10
	jb	NEAR $L$in_prologue
	mov	rcx,rsi
	mov	ecx,154
	DD	0xa548f3fc
$L$in_prologue:
	call	QWORD[__imp_RtlVirtualUnwind]
	add	rsp,64
	pop	rdi
	pop	rsi
	DB	0F3h,0C3h

section	.pdata rdata align=4
ALIGN	4
	DD	$L$SEH_begin_aesni_encrypt wrt ..imagebase
	DD	$L$SEH_end_aesni_encrypt wrt ..imagebase
	DD	$L$SEH_info_aesni_encrypt wrt ..imagebase
section	.xdata rdata align=8
ALIGN	8
$L$SEH_info_aesni_encrypt:
DB	9,0,0,0
	DD	se_handler wrt ..imagebase
	DD	$L$oop_enc1_1 wrt ..imagebase,$L$in_prologue wrt ..imagebase

; CHECK: RELOCATION RECORDS FOR [.text]:
; CHECK-NEXT: OFFSET           TYPE                     VALUE
; CHECK-NEXT: 0000000000000055 IMAGE_REL_AMD64_REL32    OPENSSL_ia32cap_P
; CHECK-NEXT: 000000000000005c IMAGE_REL_AMD64_REL32    L$table
; CHECK-NEXT: 0000000000000064 IMAGE_REL_AMD64_REL32    L$table
; CHECK-NEXT: 00000000000000b0 IMAGE_REL_AMD64_REL32    __imp_RtlVirtualUnwind
; CHECK: RELOCATION RECORDS FOR [.pdata]:
; CHECK-NEXT: OFFSET           TYPE                     VALUE
; CHECK-NEXT: 0000000000000000 IMAGE_REL_AMD64_ADDR32NB L$SEH_begin_aesni_encrypt
; CHECK-NEXT: 0000000000000004 IMAGE_REL_AMD64_ADDR32NB L$SEH_end_aesni_encrypt
; CHECK-NEXT: 0000000000000008 IMAGE_REL_AMD64_ADDR32NB L$SEH_info_aesni_encrypt
; CHECK: RELOCATION RECORDS FOR [.xdata]:
; CHECK-NEXT: OFFSET           TYPE                     VALUE
; CHECK-NEXT: 0000000000000004 IMAGE_REL_AMD64_ADDR32NB se_handler
; CHECK-NEXT: 0000000000000008 IMAGE_REL_AMD64_ADDR32NB L$oop_enc1_1
; CHECK-NEXT: 000000000000000c IMAGE_REL_AMD64_ADDR32NB L$in_prologue
; CHECK: Contents of section .text:
; CHECK-NEXT:  0000 48897c24 08488974 24104889 e04889cf  H.|$.H.t$.H..H..
; CHECK-NEXT:  0010 4889d6f3 0f1efa0f 1017418b 80f00000  H.........A.....
; CHECK-NEXT:  0020 00410f10 00410f10 48104d8d 40200f57  .A...A..H.M.@ .W
; CHECK-NEXT:  0030 d0660f38 dcd1ffc8 410f1008 4d8d4010  .f.8....A...M.@.
; CHECK-NEXT:  0040 0f85ebff ffff660f 38ddd166 0fefc00f  ......f.8..f....
; CHECK-NEXT:  0050 1116448b 1d040000 004c8d15 00000000  ..D......L......
; CHECK-NEXT:  0060 660f6f1d 00000000 c5fe6f44 2440488b  f.o.......oD$@H.
; CHECK-NEXT:  0070 7c240848 8b742410 f3c39090 90909090  |$.H.t$.........
; CHECK-NEXT:  0080 56574883 ec40498b 4078498b 71084d8b  VWH..@I.@xI.q.M.
; CHECK-NEXT:  0090 5938458b 134e8d14 164c39d3 0f820c00  Y8E..N...L9.....
; CHECK-NEXT:  00a0 00004889 f1b99a00 0000fcf3 48a5ff15  ..H.........H...
; CHECK-NEXT:  00b0 00000000 4883c440 5f5ef3c3           ....H..@_^..
; CHECK: Contents of section .rdata:
; CHECK-NEXT:  0000 0d0e0f0c 0d0e0f0c 0d0e0f0c 0d0e0f0c  ................
; CHECK-NEXT:  0010 01000000 00000000 00000000 00000000  ................
; CHECK-NEXT:  0020 41455320 666f7220 496e7465 6c009090  AES for Intel...
; CHECK-NEXT:  0030 90909090 90909090 90909090 90909090  ................
; CHECK: Contents of section .pdata:
; CHECK-NEXT:  0000 00000000 00000000 00000000           ............
; CHECK: Contents of section .xdata:
; CHECK-NEXT:  0000 09000000 00000000 00000000 00000000  ................
