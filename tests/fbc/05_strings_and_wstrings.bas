' Test 05: Dynamic STRING, fixed STRING * N, ZSTRING, WSTRING, and string functions

dim as string s1 = "Hello"
dim as string s2 = "FreeBASIC"
dim as string s3 = s1 + ", " + s2 + "!"
print "s3="; s3; " len="; len(s3)
print "left="; left(s3, 5); " right="; right(s3, 10); " mid="; mid(s3, 8, 9)

' MID$ statement mutation
dim as string m = "abcdef"
mid(m, 3, 2) = "XY"
print "mid_mut="; m

' Search, case, trim, conversion
print "instr="; instr(s3, "BASIC"); " ucase="; ucase("AbC12"); " lcase="; lcase("AbC12")
print "trim=["; trim("  hi  "); "] space=["; space(3); "] str="; str(12345); " val="; clng(val("678"))
print "asc="; asc("A"); " chr="; chr(66, 67)

' Function returning dynamic STRING
function greet(byref who as const string) as string
    return "Hi, " + who + "!"
end function
print "fn_str="; greet("PIR")

' Fixed-length string and ZSTRING * N
dim as string * 10 fstr = "abc"
dim as zstring * 16 zstr = "zhello"
print "fstr=["; fstr; "] len="; len(fstr)
print "zstr=["; zstr; "] len="; len(zstr)

' WSTRING
dim as wstring * 16 ws = wstr("wide123")
print "wlen="; len(ws); " wasc="; asc(ws, 1); " "; asc(ws, 5)
