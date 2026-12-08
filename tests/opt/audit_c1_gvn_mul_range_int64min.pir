// OPT_LEVEL: -O2
// EXPECT_RET: 0
// Regression test: GVN PIR_OP_MUL signed range propagation must handle INT64_MIN
// without signed negation UB or miscomputing bounds when lo == INT64_MIN.

target "aarch64-apple-darwin"

func @check_mul_neg(%x: i64) -> i32 cc "c" noinline {
.entry:
    %le1 = cmp_le_s.i64 %x, 1
    br %le1, .in_range, .other
.in_range:
    // Here %x has range [INT64_MIN, 1].
    // Previously -INT64_MIN overflowed/clamped and miscomputed %y's range!
    %y = mul.i64 %x, 2 [wrap]
    %neg = cmp_lt_s.i64 %y, 0
    %res = select.i32 %neg, 1, 0
    ret %res
.other:
    ret 0
}

func @check_mul_min_one(%x: i64) -> i64 cc "c" noinline {
.entry:
    %le0 = cmp_le_s.i64 %x, 0
    br %le0, .in_range, .other
.in_range:
    // %x in [INT64_MIN, 0]; multiplying by 1 must preserve exact INT64_MIN.
    %y = mul.i64 %x, 1 [wrap]
    ret %y
.other:
    ret 0
}

export func @main() -> i32 cc "c" {
.entry:
    // -5 <= 1 -> y = -10 < 0 -> must return 1 (not folded to 0!)
    %r1 = call @check_mul_neg(-5)
    %ok1 = cmp_eq.i32 %r1, 1
    br %ok1, .c2, .fail
.c2:
    // INT64_MIN * 2 wraps to 0 -> not < 0 -> must return 0
    %min64 = shl.i64 1, 63 [mask]
    %r2 = call @check_mul_neg(%min64)
    %ok2 = cmp_eq.i32 %r2, 0
    br %ok2, .c3, .fail
.c3:
    // INT64_MIN * 1 == INT64_MIN
    %r3 = call @check_mul_min_one(%min64)
    %ok3 = cmp_eq.i64 %r3, %min64
    br %ok3, .pass, .fail
.pass:
    ret 0
.fail:
    ret 1
}
