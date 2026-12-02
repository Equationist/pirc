// Regression: PIC18 short-branch word-size estimator with multi-word mul_wide ops.
target "pic18-unknown-elf"

func @big_branch(%c: i16, %a: i16, %b: i16) -> i16 noinline nounwind {
.entry:
    %cond = cmp_ne.i16 %c, 0
    br %cond, .then, .else
.then:
    %lo1, %hi1 = mul_wide_s.i16 %a, %b
    %lo2, %hi2 = mul_wide_s.i16 %lo1, %hi1
    %lo3, %hi3 = mul_wide_s.i16 %lo2, %hi2
    %lo4, %hi4 = mul_wide_s.i16 %lo3, %hi3
    %lo5, %hi5 = mul_wide_s.i16 %lo4, %hi4
    %r = add.i16 %lo5, %hi5 [wrap]
    ret %r
.else:
    ret 42
}

func @main() -> i32 nounwind {
.entry:
    %r1 = call @big_branch(0, 13, 17)
    %r2 = call @big_branch(1, 13, 17)
    %s  = add.i16 %r1, %r2 [wrap]
    %b  = and.i16 %s, 255
    %r  = zext.i32 %b
    ret %r
}
