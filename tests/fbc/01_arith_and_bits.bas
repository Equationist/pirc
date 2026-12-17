' Test 01: Integer widths, arithmetic, bitwise, shifts, boolean, EQV/IMP, ABS/SGN

dim as byte     b  = -120
dim as ubyte    ub = 250
dim as short    s  = -30000
dim as ushort   us = 60000
dim as long     l  = -1000000
dim as ulong    ul = 3000000000ul
dim as integer  i  = -1234567890123ll
dim as uinteger ui = 9876543210987ull
dim as longint  ll = -900000000000000ll
dim as ulongint ull = 18000000000000000ull

print "b="; b; " ub="; ub
print "s="; s; " us="; us
print "l="; l; " ul="; ul
print "i="; i; " ui="; ui
print "ll="; ll; " ull="; ull

' Integer division and MOD (signed & unsigned)
print "div="; (-17 \ 5); " mod="; (-17 mod 5)
print "udiv="; (culng(3000000000ul) \ 7ul); " umod="; (culng(3000000000ul) mod 7ul)

' Bitwise & shifts (arithmetic vs logical right shift)
dim as long negv = -16
dim as ulong posv = &hF0000000ul
print "sar="; (negv shr 2); " shr="; (posv shr 4); " shl="; (1l shl 12)
print "and="; (&hF0 and &h3C); " or="; (&hF0 or &h0F); " xor="; (&hAA xor &h55); " not="; (not 0l)

' EQV and IMP (integer and boolean)
dim as long p = &h0F, q = &h33
print "eqv="; (p eqv q); " imp="; (p imp q)
dim as boolean bt = true, bf = false
print "bt="; bt; " bf="; bf; " not_bt="; (not bt); " not_bf="; (not bf)
print "b_eqv="; (bt eqv bf); " b_imp="; (bt imp bf); " bf_imp="; (bf imp bt)
dim as integer nz = 42, zv = 0
print "b2i="; cint(bt); " "; cint(bf); " i2b="; cbool(nz); " "; cbool(zv)

' Comparisons returning integer (0 / -1) vs boolean (false / true)
dim as integer cmp_i = (10 > 5)
dim as boolean cmp_b = (10 > 5)
print "cmp_i="; cmp_i; " cmp_b="; cmp_b

' ABS and SGN
print "abs="; abs(-42l); " "; abs(ll); " sgn="; sgn(-99l); " "; sgn(0l); " "; sgn(77l)
