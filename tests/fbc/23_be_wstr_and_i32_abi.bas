' Regression test for:
'  1. Big-endian WSTRING literals emitted as .i32/.i16 items (not little-endian .bytes)
'  2. i32 signext/zeroext on C-ABI parameters and return values (e.g. s390x / ppc64)
'  3. Variadic call arguments restricting signext/zeroext to i8/i16 (never i32)

Enum MyColor
    RED = 1
    GREEN = 2
End Enum

Extern "C"
    Declare Function c_varfn (ByVal fmt As Const ZString Ptr, ...) As Long
End Extern

Dim Shared g_wstatic As WString * 6 = WStr("XY")

Function add_i32 Cdecl (ByVal a As Long, ByVal b As ULong, ByVal c As MyColor) As Long
    Dim w As Const WString Ptr = @WStr("ABC")
    Dim r As Long = c_varfn("%d %u", a, b)
    Return a + CLng(b) + CLng(c) + CLng(w[0]) + CLng(g_wstatic[0]) + r
End Function

Function ret_u32 Cdecl (ByVal x As ULong) As ULong
    Return x + 1
End Function

Print add_i32(1, 2, RED); ret_u32(5)
