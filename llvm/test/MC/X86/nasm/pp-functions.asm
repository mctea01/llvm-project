; RUN: llvm-mc --nasm -triple x86_64-pc-linux-gnu -filetype=obj -o %t %s
; RUN: llvm-objdump -s -j .data %t | FileCheck %s
; NASM 3.x preprocessor functions, single-line macro parameter modifiers,
; aliases, %[...], %, and the new conditionals. The section contents match
; NASM 3.02.

bits 64
section .data
%define list a,b,46
db %abs(-5), %abs(3), %count(), %count(1), %count(5,q), %count(list)
db %count(%[list])
db %b2hs("AB"), %b2hs("AB",":")
db %chr(65,66,10), %chr(256+65, -1), %chr()
db %cond(1,"t","f"), %cond(0,"t","f"), %cond(0,"t") 9
db %eval(2+3,2*3), %eval(-5)
db %find(a,b,c,d), %find(a,b,a,c), %find(a), %findi(A,b,a)
dq %hex(255), %hex(-1)
db %hs2b("00010203 4 0506 07 8","9"), %hs2b("a1b"), %hs2b("abc")
db %isdef(list), %isndef(list), %isidn(a,a), %isnum(5), %isidn({a,)})
db %null(xyz) 7
db %num(255), %num(255,4,16), %num(255,-1,-16), %num(0), %num(10,,2)
db %num(255,1,16), %num(255,2,10), %num(100,-1,64), %num(-1,-1,64)
db %ord("ABC"), %ord("ABC",2,2), %ord("ABCD",0,2), %ord("ABCD",2,-1)
db %sel(2,"one","two","three")
db %selbits(1,2,3), %selbits(1,2), %selbits(5)
db %str(TEST, x), %str({a,b})
db %strcat("a",'b'), %strlen("abc"), %substr("xyzw",2), %substr("xyzw",2,1)
db %tok("1+2")
dq %limit(passes), %limit(lines), %limit(params,maximum), %limit(bogus)
%define greedy(a,b,c+) a + 66 %, b * 3 %, c
db greedy(1,2)
db greedy(1,2,3,4)
%define xyzzy(=expr,&val,=hex/x) expr, val, hex
%define plugh(x) xyzzy(x,x,x)
db plugh(13+5)
%define rad(=a/b,=b/q,=c/X,=d/u,=e/xu) a, b, c
dq rad(-2,8,255,-1,-1)
%define q(&&x) x
db q("a"), q(b c)
%define ereg(foo,) e %+ foo
%define myreg() 3
db myreg()
%ifdef %abs
db 1
%endif
%if %isdef(%isfile)
db 2
%endif
%define alpha(&x) x
%define alpha(&x,y) y dup (x)
%define alpha(s,&x,y) y dup (x,s)
db %map(alpha,foo,bar,baz,quux)
db %map(alpha::2,foo,2,baz,3)
db %map(alpha:("!"):2,foo,2,baz,1)
%define join(sep) ''
%define _join(sep,str) sep,str
%define join(sep,s1,sn+) %strcat(s1, %map(_join:(sep) %, sn))
db join(':'), join(':','a'), join(':','a','b','c')
%if 0
%elifbogus
db 3
%else
db 4
%endif
%defalias OLD NEW
%define NEW 123
db OLD
%ifdefalias OLD
db 4
%endif
%undef OLD
%ifndef NEW
db 5
%endif
%undefalias OLD
%ifndefalias OLD
db 6
%endif
%define Foo64 77
db Foo%[__?BITS?__]
%ifdirective %ifndef
db 8
%endif
%ifdirective "db"
db 9
%endif
%ifndirective %bogus
db 10
%endif
%ifndirective [section]
db 11
%endif
%if %isdirective(times) && !%isfile("/nonexistent/x")
db 12
%else
db 13
%endif
%pathsearch PS "nonexistent.inc"
db PS
; CHECK:      0000 05030101 02010334 31343234 313a3432  .......414241:42
; CHECK-NEXT: 0010 41420a41 ff746609 0506fb00 020002ff  AB.A.tf.........
; CHECK-NEXT: 0020 00000000 000000ff ffffffff ffffff00  ................
; CHECK-NEXT: 0030 01020304 05060708 09a10bab 0c010001  ................
; CHECK-NEXT: 0040 01000732 35353030 66663078 66663031  ...25500ff0xff01
; CHECK-NEXT: 0050 30313066 35353141 665f5f5f 5f5f5f5f  010f551Af_______
; CHECK-NEXT: 0060 5f5f5f41 42434142 42434474 776f0302  ___ABCABBCDtwo..
; CHECK-NEXT: 0070 05544553 542c2078 612c6261 6203797a  .TEST, xa,bab.yz
; CHECK-NEXT: 0080 777903ff ffffffff ffff3f00 94357700  wy........?..5w.
; CHECK-NEXT: 0090 000000ff ffff3f00 00000000 00000000  ......?.........
; CHECK-NEXT: 00a0 00000043 06430603 04123133 2b3512fe  ...C.C....13+5..
; CHECK-NEXT: 00b0 ffffffff ffffff08 00000000 000000ff  ................
; CHECK-NEXT: 00c0 00000000 00000061 62206303 0102666f  .......ab c...fo
; CHECK-NEXT: 00d0 6f626172 62617a71 75757866 6f6f666f  obarbazquuxfoofo
; CHECK-NEXT: 00e0 6f62617a 62617a62 617a666f 6f21666f  obazbazbazfoo!fo
; CHECK-NEXT: 00f0 6f216261 7a216161 3a623a63 7b040506  o!baz!aa:b:c{...
; CHECK-NEXT: 0100 4d08090a 0b0d6e6f 6e657869 7374656e  M.....nonexisten
; CHECK-NEXT: 0110 742e696e 63                          t.inc
