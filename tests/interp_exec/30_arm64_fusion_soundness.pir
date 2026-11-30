// EXPECT_RET: 89
// Regression test for ARM64 fusion soundness bugs (Tranche 1):
// 1. ((x >> 5) & 1) branch and select (ubfx_and vs outer fusion)
// 2. ((~x) & (1 << 4)) branch (bic vs single-bit test)
// 3. a*b + (c << 2) and (c << 3) + zext(x < y) (madd/cinc vs Pass E shifted add)
// 4. zext.i64(shl.i32(trunc.i32(dirty_i64), 0)) and rotl.i32(..., 0) (dirty upper-32 zeroing)

target "aarch64-apple-darwin"

func @test_bug1(%x: i32) -> i32 noinline {
.entry:
    %s5 = shr.i32 %x, 5 [mask]
    %b5 = and.i32 %s5, 1
    %c5 = cmp_ne.i32 %b5, 0
    br %c5, .t5, .f5

.t5:
    jmp .m5(10)

.f5:
    jmp .m5(20)

.m5(%r1: i32):
    %s3 = shr.i32 %x, 3 [mask]
    %b3 = and.i32 %s3, 1
    %c3 = cmp_ne.i32 %b3, 0
    %r2 = select.i32 %c3, 1, 0
    %tot = add.i32 %r1, %r2 [wrap]
    ret %tot
}

func @test_bug2(%x: i32) -> i32 noinline {
.entry:
    %nx = xor.i32 %x, -1
    %m  = and.i32 %nx, 16
    %c  = cmp_ne.i32 %m, 0
    br %c, .yes, .no

.yes:
    ret 7

.no:
    ret 3
}

func @test_bug3(%a: i32, %b: i32, %c: i32, %x: i32, %y: i32) -> i32 noinline {
.entry:
    %mul = mul.i32 %a, %b [wrap]
    %sh2 = shl.i32 %c, 2 [mask]
    %r1  = add.i32 %mul, %sh2 [wrap]

    %sh3 = shl.i32 %c, 3 [mask]
    %lt  = cmp_lt_s.i32 %x, %y
    %zlt = zext.i32 %lt
    %r2  = add.i32 %sh3, %zlt [wrap]

    %tot = add.i32 %r1, %r2 [wrap]
    ret %tot
}

func @test_bug4(%dirty: i64) -> i32 noinline {
.entry:
    %t   = trunc.i32 %dirty
    %s0  = shl.i32 %t, 0 [mask]
    %z1  = zext.i64 %s0
    %r0  = rotl.i32 %t, 0
    %z2  = zext.i64 %r0
    %hi1 = shr.i64 %z1, 32 [mask]
    %hi2 = shr.i64 %z2, 32 [mask]
    %bad1 = cmp_ne.i64 %hi1, 0
    %bad2 = cmp_ne.i64 %hi2, 0
    %p1  = select.i64 %bad1, 100, 0
    %p2  = select.i64 %bad2, 100, 0
    %s1  = add.i64 %z1, %z2 [wrap]
    %s2  = add.i64 %s1, %p1 [wrap]
    %s3  = add.i64 %s2, %p2 [wrap]
    %out = trunc.i32 %s3
    ret %out
}

export func @main() -> i32 cc "c" {
.entry:
    %a1 = call @test_bug1(40)
    %a2 = call @test_bug1(8)
    %b1 = call @test_bug2(15)
    %b2 = call @test_bug2(31)
    %c1 = call @test_bug3(3, 4, 2, 1, 5)
    %d1 = call @test_bug4(1311768464867721221)
    %s0 = add.i32 %a1, %a2 [wrap]
    %s1 = add.i32 %s0, %b1 [wrap]
    %s2 = add.i32 %s1, %b2 [wrap]
    %s3 = add.i32 %s2, %c1 [wrap]
    %s4 = add.i32 %s3, %d1 [wrap]
    ret %s4
}
