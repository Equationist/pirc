// OPT_LEVEL: -O2
// EXPECT_RET: 1
// Regression (B1-6): gvn_apply_cond_fact must not invoke signed 64-bit integer
// overflow UB (INT64_MIN - 1) on cmp_lt_u.i64 %x, 0x8000000000000000.
target "aarch64-apple-darwin"

func @check_lt_u_signbit(%x: i64) -> i32 cc "internal" noinline nounwind {
.entry:
    // 9223372036854775808 == 0x8000000000000000
    %c = cmp_lt_u.i64 %x, 9223372036854775808
    br %c, .nonneg, .neg
.nonneg:
    %ok = cmp_ge_s.i64 %x, 0
    %r1 = zext.i32 %ok
    ret %r1
.neg:
    %ok2 = cmp_lt_s.i64 %x, 0
    %r2 = zext.i32 %ok2
    ret %r2
}

export func @main() -> i32 cc "c" nounwind {
.entry:
    %a = call @check_lt_u_signbit(123)
    %b = call @check_lt_u_signbit(-5)
    %r = and.i32 %a, %b
    ret %r
}
