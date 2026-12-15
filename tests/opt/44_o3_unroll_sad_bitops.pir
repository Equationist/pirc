; OPT_LEVEL: -O3
; EXPECT_LIR_CONTAINS: popcnt.i64
; EXPECT_LIR_CONTAINS: ctz.i64
; EXPECT_LIR_CONTAINS: zext.v8i16
; EXPECT_LIR_CONTAINS: extract.v8i16
; EXPECT_LIR_FORBIDS: loop
; EXPECT_RET: 0

.target "aarch64-apple-darwin"

.rodata @db_tbl, align 1
    .bytes "\0\x010\x0291\x1c\x03=:2*&\x1d\x11\x04>7;$53+\x16-'!\x1e\x18\x12\x0c\x05?/8\x1b<)%\x106#4\x15, \x17\x0b.\x1a(\x0f\"\x14\x1f\n\x19\x0e\x13\t\r\x08\x07\x06"
.enddata
.rodata @arr_a, align 1
    .bytes "\n\x14\x1e(2<FPZdnx\x82\x8c\x96\xa0"
.enddata
.rodata @arr_b, align 1
    .bytes "\0\x19\x142(F<ZPnd\x82x\x96\x8c\xaa"
.enddata

.proc @test_popcnt (%x: i64) : i64, cc "c", noinline
entry:
    %s1 = shr.i64 %x, 1
    %m1 = and.i64 %s1, 6148914691236517205
    %x1 = sub.i64 %x, %m1
    %a2 = and.i64 %x1, 3689348814741910323
    %s2 = shr.i64 %x1, 2
    %b2 = and.i64 %s2, 3689348814741910323
    %x2 = add.i64 %a2, %b2
    %s3 = shr.i64 %x2, 4
    %a3 = add.i64 %x2, %s3
    %x3 = and.i64 %a3, 1085102592571150095
    %p4 = mul.i64 %x3, 72340172838076673
    %r = shr.i64 %p4, 56
    ret %r
.endproc

.proc @test_ctz (%x: i64) : i32, cc "c", noinline
entry:
    %neg = sub.i64 0, %x
    %lsb = and.i64 %x, %neg
    %mul = mul.i64 %lsb, 285870213051386505
    %idx = shr.i64 %mul, 58
    %tbl = addr @db_tbl
    %ptr = ptr_add.i64 %tbl, %idx
    %val = load.i8 %ptr, align 1
    %res = zext.i32 %val
    ret %res
.endproc

.proc @test_sad16 (%a: ptr, %b: ptr) : i32, cc "c", noinline
entry:
    jmp loop(0, 0)
loop (%i: i32, %acc: i32):
    %c = cmp_lt_s.i32 %i, 16
    br %c, body, exit
body:
    %i64 = sext.i64 %i
    %pa = ptr_add.i64 %a, %i64
    %pb = ptr_add.i64 %b, %i64
    %va8 = load.i8 %pa, align 1
    %vb8 = load.i8 %pb, align 1
    %va = zext.i32 %va8
    %vb = zext.i32 %vb8
    %d = sub.i32 %va, %vb
    %neg = sub.i32 0, %d
    %lt = cmp_lt_s.i32 %d, 0
    %ad = select.i32 %lt, %neg, %d
    %na = add.i32 %acc, %ad
    %ni = add.i32 %i, 1
    jmp loop(%ni, %na)
exit:
    ret %acc
.endproc

.proc @test_unroll (%base: i32) : i32, cc "c", noinline
entry:
    jmp loop(0, %base)
loop (%i: i32, %sum: i32):
    %c = cmp_lt_s.i32 %i, 4
    br %c, body, exit
body:
    %t = mul.i32 %i, 3
    %ns = add.i32 %sum, %t
    %ni = add.i32 %i, 1
    jmp loop(%ni, %ns)
exit:
    ret %sum
.endproc

.proc export @main () : i32, cc "c"
entry:
    %p1 = call @test_popcnt(1085102592571150095)
    %ok1 = cmp_eq.i64 %p1, 32
    br %ok1, c2, fail
c2:
    %z0 = call @test_ctz(0)
    %ok2 = cmp_eq.i32 %z0, 0
    br %ok2, c3, fail
c3:
    %z41 = call @test_ctz(2199023255552)
    %ok3 = cmp_eq.i32 %z41, 41
    br %ok3, c4, fail
c4:
    %pa = addr @arr_a
    %pb = addr @arr_b
    %sd = call @test_sad16(%pa, %pb)
    %ok4 = cmp_eq.i32 %sd, 155
    br %ok4, c5, fail
c5:
    %ur = call @test_unroll(7)
    %ok5 = cmp_eq.i32 %ur, 25
    br %ok5, pass, fail
pass:
    ret 0
fail:
    ret 1
.endproc
