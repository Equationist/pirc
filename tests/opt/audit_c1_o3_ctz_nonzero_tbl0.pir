; OPT_LEVEL: -O3
; EXPECT_LIR_CONTAINS: ctz.i64
; EXPECT_LIR_CONTAINS: select.
; EXPECT_RET: 0
; Regression test: O3 DeBruijn ctz64 folding with tbl[0] != 0 must emit
; cmp_eq.i64 with an i8 boolean result (not i64) so the LIR verifier succeeds
; and x == 0 returns tbl[0] (63) while nonzero inputs return exact ctz(x).

.target "aarch64-apple-darwin"

.rodata @db_tbl_rot, align 1
    .bytes "?\0:\x01;/5\x02<'0\x1b6!*\x03=3%(1\x12\x1c\x147\x1e\"\x0b+\x0e\x16\x04>9.4&\x1a )2$\x11\x13\x1d\n\r\x158-\x19\x1f#\x10\t\x0c,\x18\x0f\x08\x17\x07\x06\x05"
.enddata

.proc @test_ctz_rot (%x: i64) : i32, cc "c", noinline
entry:
    %neg = sub.i64 0, %x
    %lsb = and.i64 %x, %neg
    %mul = mul.i64 %lsb, 571347909858961602
    %idx = shr.i64 %mul, 58
    %tbl = addr @db_tbl_rot
    %ptr = ptr_add.i64 %tbl, %idx
    %val = load.i8 %ptr, align 1
    %res = zext.i32 %val
    ret %res
.endproc

.proc export @main () : i32, cc "c"
entry:
    %z0 = call @test_ctz_rot(0)
    %ok0 = cmp_eq.i32 %z0, 63
    br %ok0, c1, fail
c1:
    %z1 = call @test_ctz_rot(1)
    %ok1 = cmp_eq.i32 %z1, 0
    br %ok1, c2, fail
c2:
    %v27 = shl.i64 1, 27
    %z27 = call @test_ctz_rot(%v27)
    %ok2 = cmp_eq.i32 %z27, 27
    br %ok2, c3, fail
c3:
    %v63 = shl.i64 1, 63
    %z63 = call @test_ctz_rot(%v63)
    %ok3 = cmp_eq.i32 %z63, 63
    br %ok3, pass, fail
pass:
    ret 0
fail:
    ret 1
.endproc
