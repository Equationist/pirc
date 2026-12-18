' Regression test for NAKED procedure .asm string escaping and symbol underscore prefix.

Dim Shared g_naked_sym As Long = 7

Sub my_naked_proc Naked ()
    Asm
        nop
        .asciz "quoted\ttext"
        .quad g_naked_sym
    End Asm
End Sub

Print g_naked_sym
