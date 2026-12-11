        AREA    |.text|, CODE, READONLY
        casal   x0, x1, [x2]
        ldadd   w0, w1, [x2]
        crc32b  w0, w1, w2
        aese    v0.16b, v1.16b
        sha256h q0, q1, v2.4s
        sdot    v0.4s, v1.16b, v2.16b
        fmla    v0.8h, v1.8h, v2.8h
        ldapr   x0, [x1]
        add     z0.s, z1.s, z2.s
        END
