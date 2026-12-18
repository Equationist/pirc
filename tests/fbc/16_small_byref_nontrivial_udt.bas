' Regression test for < ptr_size BYREF, BYDESC, THIS, non-trivial BYVAL, and hidden-return UDT params.
' Previously allocated 1/2/4-byte stack slots and stored 8-byte pointers into them (stack buffer overflow).

Type SmallPod
    b As UByte
End Type

Dim Shared g_dtor_sum As Long = 0

Type SmallBox
    v As UByte
    Declare Constructor(ByVal x As UByte = 0)
    Declare Constructor(ByRef rhs As SmallBox)
    Declare Destructor()
    Declare Sub AddOne()
    Declare Function GetVal() As Long
End Type

Constructor SmallBox(ByVal x As UByte)
    This.v = x
End Constructor

Constructor SmallBox(ByRef rhs As SmallBox)
    This.v = rhs.v
End Constructor

Destructor SmallBox()
    g_dtor_sum += This.v
End Destructor

Sub SmallBox.AddOne()
    This.v = This.v + 1
End Sub

Function SmallBox.GetVal() As Long
    Return This.v
End Function

Sub BumpSmallByRef(ByRef b As Byte, ByRef s As Short, ByRef l As Long, ByRef fl As Boolean, ByRef p As SmallPod)
    b = b + 3
    s = s + 100
    l = l + 1000
    fl = Not fl
    p.b = p.b + 5
End Sub

Function SumByteArr(arr() As Byte, ByVal lo As Integer, ByVal hi As Integer) As Long
    Dim acc As Long = 0
    For i As Integer = lo To hi
        acc += arr(i)
    Next
    Return acc
End Function

Function SumShortArr(arr() As Short, ByVal lo As Integer, ByVal hi As Integer) As Long
    Dim acc As Long = 0
    For i As Integer = lo To hi
        acc += arr(i)
    Next
    Return acc
End Function

Function TakeSmallBoxByVal(ByVal bx As SmallBox) As Long
    bx.AddOne()
    Return bx.GetVal()
End Function

Function MakeSmallBox(ByVal x As UByte) As SmallBox
    Dim res As SmallBox = SmallBox(x)
    res.AddOne()
    Return res
End Function

Dim b As Byte = 10
Dim s As Short = 200
Dim l As Long = 3000
Dim fl As Boolean = False
Dim p As SmallPod
p.b = 7
BumpSmallByRef(b, s, l, fl, p)
Print "byref:"; b; s; l; fl; p.b

Dim ba(0 To 3) As Byte = {1, 2, 3, 4}
Dim sa(0 To 2) As Short = {10, 20, 30}
Print "bydesc:"; SumByteArr(ba(), 0, 3); SumShortArr(sa(), 0, 2)

Scope
    Dim bx As SmallBox = SmallBox(40)
    bx.AddOne()
    Dim v1 As Long = TakeSmallBoxByVal(bx)
    Dim bx2 As SmallBox = MakeSmallBox(90)
    Print "box:"; bx.GetVal(); v1; bx2.GetVal()
End Scope
Print "dtors:"; g_dtor_sum
