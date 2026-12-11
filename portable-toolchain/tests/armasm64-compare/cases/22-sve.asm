; SVE instructions. If armasm64 rejects them, accepting them is an LLVM
; extension.
        AREA    |.text|, CODE, READONLY
        add     z0.s, z1.s, z2.s
        ptrue   p0.s
        ld1w    {z0.s}, p0/z, [x0]
        ret
        END
