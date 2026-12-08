// OPT_LEVEL: -O3
// EXPECT_LIR_CONTAINS: ctz.i64
// EXPECT_LIR_CONTAINS: select.
// EXPECT_RET: 0
// Regression test: O3 DeBruijn ctz64 folding with tbl[0] != 0 must emit
// cmp_eq.i64 with an i8 boolean result (not i64) so the LIR verifier succeeds
// and x == 0 returns tbl[0] (63) while nonzero inputs return exact ctz(x).

target "aarch64-apple-darwin"

@db_tbl_rot = data align 1 {
    "\x3f\x00\x3a\x01\x3b\x2f\x35\x02\x3c\x27\x30\x1b\x36\x21\x2a\x03\x3d\x33\x25\x28\x31\x12\x1c\x14\x37\x1e\x22\x0b\x2b\x0e\x16\x04\x3e\x39\x2e\x34\x26\x1a\x20\x29\x32\x24\x11\x13\x1d\x0a\x0d\x15\x38\x2d\x19\x1f\x23\x10\x09\x0c\x2c\x18\x0f\x08\x17\x07\x06\x05"
}

func @test_ctz_rot(%x: i64) -> i32 cc "c" noinline {
.entry:
    %neg = sub.i64 0, %x [wrap]
    %lsb = and.i64 %x, %neg
    %mul = mul.i64 %lsb, 571347909858961602 [wrap]
    %idx = shr.i64 %mul, 58 [mask]
    %tbl = addr @db_tbl_rot
    %ptr = ptr_add.i64 %tbl, %idx
    %val = load.i8 %ptr, align 1
    %res = zext.i32 %val
    ret %res
}

export func @main() -> i32 cc "c" {
.entry:
    // x == 0 -> tbl[0] == 63
    %z0 = call @test_ctz_rot(0)
    %ok0 = cmp_eq.i32 %z0, 63
    br %ok0, .c1, .fail
.c1:
    // x == 1 -> ctz == 0
    %z1 = call @test_ctz_rot(1)
    %ok1 = cmp_eq.i32 %z1, 0
    br %ok1, .c2, .fail
.c2:
    // x == 1 << 27 -> ctz == 27
    %v27 = shl.i64 1, 27 [mask]
    %z27 = call @test_ctz_rot(%v27)
    %ok2 = cmp_eq.i32 %z27, 27
    br %ok2, .c3, .fail
.c3:
    // x == 1 << 63 -> ctz == 63
    %v63 = shl.i64 1, 63 [mask]
    %z63 = call @test_ctz_rot(%v63)
    %ok3 = cmp_eq.i32 %z63, 63
    br %ok3, .pass, .fail
.pass:
    ret 0
.fail:
    ret 1
}
