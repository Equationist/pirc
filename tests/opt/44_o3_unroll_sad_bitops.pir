// OPT_LEVEL: -O3
// EXPECT_LIR_CONTAINS: popcnt.i64
// EXPECT_LIR_CONTAINS: ctz.i64
// EXPECT_LIR_CONTAINS: zext.v8i16
// EXPECT_LIR_CONTAINS: extract.v8i16
// EXPECT_LIR_FORBIDS: .loop
// EXPECT_RET: 0

target "aarch64-apple-darwin"

@db_tbl = data align 1 {
    "\x00\x01\x30\x02\x39\x31\x1c\x03\x3d\x3a\x32\x2a\x26\x1d\x11\x04\x3e\x37\x3b\x24\x35\x33\x2b\x16\x2d\x27\x21\x1e\x18\x12\x0c\x05\x3f\x2f\x38\x1b\x3c\x29\x25\x10\x36\x23\x34\x15\x2c\x20\x17\x0b\x2e\x1a\x28\x0f\x22\x14\x1f\x0a\x19\x0e\x13\x09\x0d\x08\x07\x06"
}

@arr_a = data align 1 { "\x0a\x14\x1e\x28\x32\x3c\x46\x50\x5a\x64\x6e\x78\x82\x8c\x96\xa0" }
@arr_b = data align 1 { "\x00\x19\x14\x32\x28\x46\x3c\x5a\x50\x6e\x64\x82\x78\x96\x8c\xaa" }

func @test_popcnt(%x: i64) -> i64 cc "c" noinline {
.entry:
    %s1 = shr.i64 %x, 1 [mask]
    %m1 = and.i64 %s1, 6148914691236517205
    %x1 = sub.i64 %x, %m1 [wrap]
    %a2 = and.i64 %x1, 3689348814741910323
    %s2 = shr.i64 %x1, 2 [mask]
    %b2 = and.i64 %s2, 3689348814741910323
    %x2 = add.i64 %a2, %b2 [wrap]
    %s3 = shr.i64 %x2, 4 [mask]
    %a3 = add.i64 %x2, %s3 [wrap]
    %x3 = and.i64 %a3, 1085102592571150095
    %p4 = mul.i64 %x3, 72340172838076673 [wrap]
    %r  = shr.i64 %p4, 56 [mask]
    ret %r
}

func @test_ctz(%x: i64) -> i32 cc "c" noinline {
.entry:
    %neg = sub.i64 0, %x [wrap]
    %lsb = and.i64 %x, %neg
    %mul = mul.i64 %lsb, 285870213051386505 [wrap]
    %idx = shr.i64 %mul, 58 [mask]
    %tbl = addr @db_tbl
    %ptr = ptr_add.i64 %tbl, %idx
    %val = load.i8 %ptr, align 1
    %res = zext.i32 %val
    ret %res
}

func @test_sad16(%a: ptr, %b: ptr) -> i32 cc "c" noinline {
.entry:
    jmp .loop(0, 0)
.loop(%i: i32, %acc: i32):
    %c = cmp_lt_s.i32 %i, 16
    br %c, .body, .exit
.body:
    %i64 = sext.i64 %i
    %pa  = ptr_add.i64 %a, %i64
    %pb  = ptr_add.i64 %b, %i64
    %va8 = load.i8 %pa, align 1
    %vb8 = load.i8 %pb, align 1
    %va  = zext.i32 %va8
    %vb  = zext.i32 %vb8
    %d   = sub.i32 %va, %vb [wrap]
    %neg = sub.i32 0, %d [wrap]
    %lt  = cmp_lt_s.i32 %d, 0
    %ad  = select.i32 %lt, %neg, %d
    %na  = add.i32 %acc, %ad [wrap]
    %ni  = add.i32 %i, 1 [wrap]
    jmp .loop(%ni, %na)
.exit:
    ret %acc
}

func @test_unroll(%base: i32) -> i32 cc "c" noinline {
.entry:
    jmp .loop(0, %base)
.loop(%i: i32, %sum: i32):
    %c = cmp_lt_s.i32 %i, 4
    br %c, .body, .exit
.body:
    %t  = mul.i32 %i, 3 [wrap]
    %ns = add.i32 %sum, %t [wrap]
    %ni = add.i32 %i, 1 [wrap]
    jmp .loop(%ni, %ns)
.exit:
    ret %sum
}

export func @main() -> i32 cc "c" {
.entry:
    // popcnt(0x0f0f0f0f0f0f0f0f) == 32
    %p1 = call @test_popcnt(1085102592571150095)
    %ok1 = cmp_eq.i64 %p1, 32
    br %ok1, .c2, .fail
.c2:
    // ctz(0) == 0 (exact match with db_tbl[0] == 0)
    %z0 = call @test_ctz(0)
    %ok2 = cmp_eq.i32 %z0, 0
    br %ok2, .c3, .fail
.c3:
    // ctz(1 << 41) == 41
    %z41 = call @test_ctz(2199023255552)
    %ok3 = cmp_eq.i32 %z41, 41
    br %ok3, .c4, .fail
.c4:
    // sad16(arr_a, arr_b) == 10 + 5 + 10*14 = 155
    %pa = addr @arr_a
    %pb = addr @arr_b
    %sd = call @test_sad16(%pa, %pb)
    %ok4 = cmp_eq.i32 %sd, 155
    br %ok4, .c5, .fail
.c5:
    // unroll(7) == 7 + 0 + 3 + 6 + 9 = 25
    %ur = call @test_unroll(7)
    %ok5 = cmp_eq.i32 %ur, 25
    br %ok5, .pass, .fail
.pass:
    ret 0
.fail:
    ret 1
}
