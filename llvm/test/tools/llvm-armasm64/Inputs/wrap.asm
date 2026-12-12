; 64-bit arithmetic wraps around instead of failing.
        AREA    |.data|, DATA
        DCQ     0x8000000000000000 / -1
        DCQ     0x7fffffffffffffff + 1
        DCQ     -0x8000000000000000
        DCQ     0x8000000000000000 :MOD: -1
        END
