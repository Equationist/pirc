' Test 02: Floating-point arithmetic, banker's rounding (nearbyint), math intrinsics

dim as single f1 = 3.5f, f2 = -1.25f
dim as double d1 = 2.5, d2 = 1.5, d3 = 0.5, d4 = -2.5, d5 = -3.5

print "fadd="; (f1 + f2); " fmul="; (f1 * f2); " fdiv="; (7.0f / 2.0f)
print "ddiv="; (7 \ 2); " "; (7 / 2)

' Banker's rounding (round-half-to-even) in FreeBASIC float->int conversions
print "round_even:"; clng(d3); clng(d2); clng(d1); clng(3.5); clng(d4); clng(d5)
print "round_sng:"; clng(0.5f); clng(1.5f); clng(2.5f); clng(-2.5f)
print "round_i64:"; clngint(10000000000.5); clngint(10000000001.5)
print "round_u64:"; culngint(10000000000.5); culngint(10000000001.5)

' INT (floor), FIX (trunc toward zero), FRAC, ABS, SQR
print "int="; int(2.7); " "; int(-2.7)
print "fix="; fix(2.7); " "; fix(-2.7)
print "abs_d="; abs(-12.25); " sqr="; clng(sqr(144.0) * 1000.0)

' Transcendental libm calls (quantized to integer milli-units for exact formatting parity)
print "sin="; clng(sin(0.5) * 1000000.0)
print "cos="; clng(cos(0.5) * 1000000.0)
print "tan="; clng(tan(0.5) * 1000000.0)
print "atn="; clng(atn(1.0) * 1000000.0)
print "atan2="; clng(atan2(1.0, 1.0) * 1000000.0)
print "log="; clng(log(2.718281828459045) * 1000000.0)
print "exp="; clng(exp(1.0) * 1000000.0)
print "pow="; clng((2.0 ^ 10.0))

' Float comparisons including -0.0 and NaN
dim as double zero_p = 0.0, zero_n = -0.0
print "z_eq="; (zero_p = zero_n); " z_ne="; (zero_p <> zero_n)
dim as double nanv = 0.0 / zero_p
print "nan_eq="; (nanv = nanv); " nan_ne="; (nanv <> nanv); " nan_lt="; (nanv < 1.0)
