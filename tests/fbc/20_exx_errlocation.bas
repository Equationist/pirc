' Regression test for -exx enabling FB_COMPOPT_ERRLOCATION (ERR / ERL / ERFN).
#lang "fblite"

Sub trigger_err_here()
    On Local Error Goto handler
    Error 17
    Exit Sub
handler:
    Dim e As Long = Err()
    Dim ln As Long = Erl()
    Dim fn As Const ZString Ptr = Erfn()
    Print "err="; e; " erl="; ln; " fn="; *fn
    Resume Next
End Sub

trigger_err_here()
Print "done"
