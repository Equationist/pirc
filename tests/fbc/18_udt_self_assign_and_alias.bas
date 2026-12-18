' Regression test for:
'  1. Overlapping UDT self-assignment (memmove vs memcpy UB, checked under --interp sanitizer)
'  2. Multiple ALIAS declarations targeting the same C symbol with differing PIR signatures
'  3. Numeric float/int coercion vs bitcast split (hCoerceScalar vs hBitcastScalar)

Type BigPod
    a As LongInt
    b As LongInt
    c As LongInt
    d As LongInt
End Type

Function poly_target Cdecl Alias "fb_test_poly_sym" (ByVal x As Long) As Long
    Return x * 3 + 1
End Function

Declare Function poly_as_ulong Cdecl Alias "fb_test_poly_sym" (ByVal x As ULong) As ULong

Extern "C"
    Declare Function my_memcmp_b Alias "memcmp" (ByVal a As UByte Ptr, ByVal b As UByte Ptr, ByVal n As UInteger) As Long
    Declare Function my_memcmp_u Alias "memcmp" (ByVal a As Any Ptr, ByVal b As Any Ptr, ByVal n As UInteger) As ULong
End Extern

Dim p As BigPod
p.a = 11 : p.b = 22 : p.c = 33 : p.d = 44
' Self-assignment (overlapping src == dst)
p = p
Dim q As BigPod = p
q = q
Print "self:"; q.a; q.b; q.c; q.d

Dim r1 As Long = poly_target(10)
Dim r2 As ULong = poly_as_ulong(20)
Print "alias:"; r1; r2

Dim b1(0 To 3) As UByte = {1, 2, 3, 4}
Dim b2(0 To 3) As UByte = {1, 2, 3, 4}
Dim c1 As Long = my_memcmp_b(@b1(0), @b2(0), 4)
Dim c2 As ULong = my_memcmp_u(@b1(0), @b2(0), 4)
Print "memcmp:"; c1; c2

' Numeric int + float coercion (must NOT bitcast!) vs bit-reinterpretation
Dim li As LongInt = 100
Dim dv As Double = 2.5
Dim dsum As Double = dv + li
Dim lg As Long = 7
Dim sv As Single = 1.5!
Dim ssum As Single = sv + lg
Print "num:"; dsum; ssum

Dim bits As Long = *Cast(Long Ptr, @sv)
Print "bits:"; bits
