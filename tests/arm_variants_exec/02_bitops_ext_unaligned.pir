; ARM Variants Exec Test 02: bitops (clz/ctz/bswap/popcnt/bitrev/rot), sext/zext, ubfx/usat, unaligned load/store

.proc @test_bitops (%x: i32) : i32, nounwind
entry:
    %lz0 = clz.i32 0
    %lz1 = clz.i32 1
    %lzx = clz.i32 %x
    %tz0 = ctz.i32 0
    %tz1 = ctz.i32 -2147483648
    %tzx = ctz.i32 %x
    %bs32 = bswap.i32 %x
    %pc = popcnt.i32 %x
    %brv = bitrev.i32 %x
    %rl = rotl.i32 %x, 11
    %rr = rotr.i32 %x, 7
    ; UBFX pattern: (x >> 5) & 0x1F
    %s5 = shr.i32 %x, 5
    %bf = and.i32 %s5, 31
    ; USAT pattern: clamp x to [0, 255]
    %neg = cmp_lt_s.i32 %x, 0
    %c0 = select.i32 %neg, 0, %x
    %hi = cmp_gt_s.i32 %c0, 255
    %sat = select.i32 %hi, 255, %c0
    %t1 = add.i32 %lz0, %lz1
    %t2 = add.i32 %t1, %lzx
    %t3 = add.i32 %t2, %tz0
    %t4 = add.i32 %t3, %tz1
    %t5 = add.i32 %t4, %tzx
    %t6 = xor.i32 %t5, %bs32
    %t7 = add.i32 %t6, %pc
    %t8 = xor.i32 %t7, %brv
    %t9 = xor.i32 %t8, %rl
    %t10 = xor.i32 %t9, %rr
    %t11 = add.i32 %t10, %bf
    %t12 = add.i32 %t11, %sat
    ret %t12
.endproc

.proc @test_ext (%v: i32) : i32, nounwind
entry:
    %b = trunc.i8 %v
    %h = trunc.i16 %v
    %sb = sext.i32 %b
    %zb = zext.i32 %b
    %sh = sext.i32 %h
    %zh = zext.i32 %h
    %m8 = and.i32 %v, 255
    %m16 = and.i32 %v, 65535
    %bs16 = bswap.i16 %h
    %zbs16 = zext.i32 %bs16
    %t1 = add.i32 %sb, %zb
    %t2 = add.i32 %t1, %sh
    %t3 = add.i32 %t2, %zh
    %t4 = xor.i32 %t3, %m8
    %t5 = xor.i32 %t4, %m16
    %t6 = add.i32 %t5, %zbs16
    ret %t6
.endproc

.proc @test_unaligned () : i32, nounwind
entry:
    ; 32-byte buffer on stack; exercise align 1 at offsets +1, +2, +3, +7, +11, +15
    %buf = alloca array(32, i8), align 4
    %p1 = ptr_add.i32 %buf, 1
    %p3 = ptr_add.i32 %buf, 3
    %p7 = ptr_add.i32 %buf, 7
    %p15 = ptr_add.i32 %buf, 15
    %p19 = ptr_add.i32 %buf, 19
    store.i16 -12345, %p1, align 1
    store.i32 305419896, %p3, align 1
    store.i64 81985529216486895, %p7, align 1
    %f32v = const.f32 3.25
    store.f32 %f32v, %p15, align 1
    %f64v = const.f64 -123.625
    store.f64 %f64v, %p19, align 1

    %r16 = load.i16 %p1, align 1
    %r32 = load.i32 %p3, align 1
    %r64 = load.i64 %p7, align 1
    %rf32 = load.f32 %p15, align 1
    %rf64 = load.f64 %p19, align 1

    %r16s = sext.i32 %r16
    %ok1 = cmp_eq.i32 %r16s, -12345
    br %ok1, chk2, fail(1)
chk2:
    %ok2 = cmp_eq.i32 %r32, 305419896
    br %ok2, chk3, fail(2)
chk3:
    %ok3 = cmp_eq.i64 %r64, 81985529216486895
    br %ok3, chk4, fail(3)
chk4:
    %fb32 = bitcast.i32 %rf32
    %exp32 = bitcast.i32 %f32v
    %ok4 = cmp_eq.i32 %fb32, %exp32
    br %ok4, chk5, fail(4)
chk5:
    %fb64 = bitcast.i64 %rf64
    %exp64 = bitcast.i64 %f64v
    %ok5 = cmp_eq.i64 %fb64, %exp64
    br %ok5, ok, fail(5)
ok:
    ret 0
fail (%c: i32):
    ret %c
.endproc

.proc export @main () : i32, cc "c"
entry:
    %u = call @test_unaligned()
    %oku = cmp_eq.i32 %u, 0
    br %oku, b_step, fail(%u)
b_step:
    %b1 = call @test_bitops(305419896)
    %b2 = call @test_bitops(-1412567295)
    %b3 = call @test_bitops(1048576)
    %e1 = call @test_ext(-20000)
    %e2 = call @test_ext(305419896)
    %e3 = call @test_ext(-128)
    %s1 = xor.i32 %b1, %b2
    %s2 = xor.i32 %s1, %b3
    %s3 = xor.i32 %s2, %e1
    %s4 = xor.i32 %s3, %e2
    %s5 = xor.i32 %s4, %e3
    %out = and.i32 %s5, 127
    ret %out
fail (%c: i32):
    ret %c
.endproc
