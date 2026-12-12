; Unwind macros in the style of the Windows SDK headers, written for these
; tests. They build .pdata and .xdata from string variables at assembly time.

        GBLS    UnwindCodes
        GBLS    FuncName
        GBLA    LabelIndex
        GBLS    LastLabel
        GBLS    ComDat

        ; Emit an instruction under a generated label, as the SDK macros do.
        MACRO
        EmitWithLabel $O1,$O2,$O3,$O4
LastLabel SETS "|Tmp.$LabelIndex|"
LabelIndex SETA LabelIndex + 1
        IF "$O4" != ""
$LastLabel $O1,$O2,$O3,$O4
        ELIF "$O3" != ""
$LastLabel $O1,$O2,$O3
        ELIF "$O2" != ""
$LastLabel $O1,$O2
        ELSE
$LastLabel $O1
        ENDIF
        MEND

        MACRO
        CheckName $Name, $Reg
        IF :RCONST:$Reg != 29
        INFO 1, "$Name: only fp is supported, not $Reg"
        ENDIF
        MEND

        MACRO
        FUNC_ENTRY $Name, $Kind
FuncName SETS "$Name"
UnwindCodes SETS ""
        IF "$Kind" == "comdat"
ComDat SETS "{|$Name|}"
        AREA |.text|$ComDat,CODE,READONLY,ALIGN=3
        ELSE
ComDat SETS ""
        AREA |.text|,CODE,READONLY
        ENDIF
        EXPORT |$Name|
|$Name| PROC
        MEND

        ; stp fp, lr, [sp, #-Amount]! ; mov fp, sp
        MACRO
        SAVE_FP_LR $Amount
        CheckName "SAVE_FP_LR", fp
        EmitWithLabel stp fp, lr, [sp, #-$Amount]!
        EmitWithLabel mov fp, sp
UnwindCodes SETS "0xE1,0x":CC:((:STR:(0x80 :OR: (($Amount / 8) - 1))):RIGHT:2)
        MEND

        MACRO
        RESTORE_FP_LR_RETURN $Amount
        EmitWithLabel ldp fp, lr, [sp], #$Amount
        ret
        MEND

        MACRO
        FUNC_END
|$FuncName._end|
        ENDP
        IF ComDat != ""
        AREA |.pdata|{|$FuncName._pdata|},ALIGN=2,READONLY,ASSOC=|.text|$ComDat
        ELSE
        AREA |.pdata|,ALIGN=2,READONLY
        ENDIF
        DCD     |$FuncName|
        RELOC   2
        DCD     |$FuncName._xdata|
        RELOC   2
        IF ComDat != ""
        AREA |.xdata|{|$FuncName._xdata|},ALIGN=2,READONLY,ASSOC=|.text|$ComDat
        ELSE
        AREA |.xdata|,ALIGN=2,READONLY
        ENDIF
|$FuncName._xdata|
        ; One code word, no epilog scopes: the E bit says the epilog
        ; matches the prolog.
        DCD     (1 << 27) :OR: (1 << 21) :OR: ((|$FuncName._end| - |$FuncName|) / 4)
        DCB     $UnwindCodes,0xE4
        ALIGN   4
        AREA |.text|$ComDat
        MEND

        END
