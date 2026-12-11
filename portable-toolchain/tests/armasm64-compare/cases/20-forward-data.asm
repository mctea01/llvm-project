; Data directives may use EQU constants defined further down.
        AREA    |.data|, DATA
        DCQ     OFF
        DCD     SIZE
OFF     EQU     16
SIZE    EQU     OFF * 4
        END
