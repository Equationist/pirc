' Copyright (c) 2026 Ummon Karpe - SPDX-License-Identifier: MIT
' Cross-platform portability probe for FreeBASIC (fbc-pir).
' Returns 42 on full pass, or 1..8 identifying the failing sub-check.

Type TRec
    tag  As Byte
    val_ As Long
    half As Short
    flag As UByte
    tail As Long
End Type

Type TItem
    k As Long
    c As Byte
End Type

Type TPair
    a   As Long
    b   As Long
    tag As Byte
End Type

Dim Shared g_tab(0 To 3) As Long = { 11, -22, 33, -44 }
Dim Shared g_acc As Long = 100

Sub MutateRec(ByRef p As TRec)
    If p.tag <> -17 Or p.val_ <> 1193046 Or p.half <> -321 Or _
       p.flag <> 99 Or p.tail <> -77777 Then
        p.val_ = -1
        Exit Sub
    End If
    p.tag = 23
    p.val_ = p.val_ + 1000
    p.half = 456
    p.flag = 7
    p.tail = p.tail - 223
End Sub

Function SumItems(ByVal arr As TItem Ptr, ByVal n As Long) As Long
    Dim As Long total = 0
    Dim As Long i
    For i = 0 To n - 1
        total = total + arr[i].k + CLng(arr[i].c)
    Next i
    Return total
End Function

Function Sum10(ByVal a0 As Byte, ByVal a1 As Long, ByVal a2 As Short, ByVal a3 As Long, _
               ByVal a4 As Byte, ByVal a5 As Long, ByVal a6 As Short, ByVal a7 As Long, _
               ByVal a8 As Byte, ByVal a9 As Long) As Long
    Return CLng(a0) * 1 + a1 * 2 + CLng(a2) * 3 + a3 * 4 + CLng(a4) * 5 + _
           a5 * 6 + CLng(a6) * 7 + a7 * 8 + CLng(a8) * 9 + a9 * 10
End Function

Function TransformPair(ByVal p As TPair) As TPair
    Dim As TPair outp
    outp.a = p.a + 10
    outp.b = p.b - 5
    outp.tag = p.tag + 1
    p.a = 999
    p.b = -999
    p.tag = 99
    Return outp
End Function

Function RecMix(ByVal n As Long, ByVal x As Long) As Long
    If n <= 0 Then Return x
    Dim As Long a = x + n * 3
    Dim As Long b = x - n * 2
    Dim As Long c = Sum10(1, -2, 3, -4, 5, -6, 7, -8, 9, -10)
    Dim As Long sub_ = RecMix(n - 1, x + 1)
    Return sub_ + a * 2 - b + (c + 55)
End Function

Sub BumpGlobal(ByVal idx As Long, ByVal delta As Long)
    g_acc = g_acc + g_tab(idx) + delta
    g_tab(idx) = g_tab(idx) + 1
End Sub

Function Dispatch(ByVal k As Long) As Long
    Select Case k
        Case 0:  Return 3
        Case 1:  Return 7
        Case 2:  Return -5
        Case 5:  Return 19
        Case 10: Return 31
        Case Else: Return k * 2
    End Select
End Function

Function CheckWidening(ByVal sb As Byte, ByVal ub As UByte, ByVal sh As Short, ByVal uh As UShort, _
                       ByVal nv As Long, ByVal dv As Long, ByVal uv As ULong) As Long
    If CLng(sb) + CLng(ub) <> 245 Then Return 0
    If CLng(sh) + CLng(uh) <> 39700 Then Return 0
    If (nv \ dv) <> -3 Or (nv Mod dv) <> -2 Then Return 0
    If ((uv Shr 8) And &hFFul) <> &h56ul Then Return 0
    Return 1
End Function

Function port_test cdecl Alias "port_test" () As Long
    Dim As TRec r
    r.tag = -17
    r.val_ = 1193046
    r.half = -321
    r.flag = 99
    r.tail = -77777
    MutateRec(r)
    If r.tag <> 23 Or r.val_ <> 1194046 Or r.half <> 456 Or _
       r.flag <> 7 Or r.tail <> -78000 Then Return 1

    Dim As TItem items(0 To 3)
    Dim As Long i
    For i = 0 To 3
        items(i).k = (i + 1) * 1000
        items(i).c = CByte((i + 1) * 10)
    Next i
    If SumItems(@items(0), 4) <> 10100 Then Return 2

    If Sum10(1, -2, 3, -4, 5, -6, 7, -8, 9, -10) <> -55 Then Return 3

    Dim As TPair p, q
    p.a = 100
    p.b = -30
    p.tag = 5
    q = TransformPair(p)
    If q.a <> 110 Or q.b <> -35 Or q.tag <> 6 Or _
       p.a <> 100 Or p.b <> -30 Or p.tag <> 5 Then Return 4

    If RecMix(5, 10) <> 195 Then Return 5

    If CheckWidening(-5, 250, -300, 40000, -17, 5, &h12345678ul) = 0 Then Return 6

    BumpGlobal(0, 5)
    BumpGlobal(1, 10)
    BumpGlobal(3, 44)
    If g_acc <> 104 Or g_tab(0) + g_tab(1) + g_tab(2) + g_tab(3) <> -19 Then Return 7

    Dim As Long sw = 0
    Dim As Long k
    For k = 0 To 10
        sw = sw + Dispatch(k)
    Next k
    If sw <> 129 Then Return 8

    Return 42
End Function
