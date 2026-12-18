' Regression test for --interp runtime fixes:
'  1. Fixed-length STRING * N and ZSTRING * N init/assign/truncation (non-negative dst_sz)
'  2. IEEE-754 round-to-nearest-even CINT/CLNG on Double and Single (@nearbyint/@nearbyintf)
'  3. User EXTERN "C" libc declarations deduplicated cleanly against fbc_pir_rt_interp.pir

Extern "C"
    Declare Function strlen (ByVal s As Const ZString Ptr) As UInteger
    Declare Function malloc (ByVal n As UInteger) As Any Ptr
    Declare Sub free (ByVal p As Any Ptr)
End Extern

Dim s1 As String * 10 = "hello"
Dim s2 As String * 5 = "abcdefgh"
Dim z1 As ZString * 12 = "world!"
Dim z2 As ZString * 4 = "123456"
s1 = "hi"
Print "fix:"; s1; "|"; s2; "|"; z1; "|"; z2
Print "lens:"; Len(z1); Len(z2); strlen(@z1)

Dim d05 As Double = 0.5
Dim d15 As Double = 1.5
Dim d25 As Double = 2.5
Dim d35 As Double = 3.5
Dim dm25 As Double = -2.5
Dim dm35 As Double = -3.5
Dim f25 As Single = 2.5!
Dim f35 As Single = 3.5!
Print "cint_d:"; CInt(d05); CInt(d15); CInt(d25); CInt(d35); CInt(dm25); CInt(dm35)
Print "cint_f:"; CInt(f25); CInt(f35)

Dim buf As UByte Ptr = malloc(16)
buf[0] = 65
buf[1] = 0
Print "libc:"; strlen(CPtr(ZString Ptr, buf))
free(buf)
