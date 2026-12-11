; Instructions from architecture extensions: LSE atomics, CRC32, AES, SHA1,
; SHA2, polynomial multiply, dot product, FP16 and RCPC.
; ARGS: -g
        AREA    |.text|, CODE, READONLY
        EXPORT  f
f       PROC
        casal   x0, x1, [x2]
        ldadd   w0, w1, [x2]
        swpal   x3, x4, [x5]
        crc32b  w0, w1, w2
        crc32cx w0, w1, x2
        aese    v0.16b, v1.16b
        aesmc   v0.16b, v0.16b
        sha1c   q0, s1, v2.4s
        sha256h q0, q1, v2.4s
        pmull   v0.1q, v1.1d, v2.1d
        sdot    v0.4s, v1.16b, v2.16b
        fmla    v0.8h, v1.8h, v2.8h
        ldapr   x0, [x1]
        ret
        ENDP
        END
