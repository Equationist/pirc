; MODE: LIR
; EXPECT_RET: 77
.target "x86_64-unknown-linux-gnu"

.proc export @main () : i32, cc "c", nounwind
entry:
    %x = const.i32 305419896
    %y = const.i32 252645135
    %a = and.i32 %x, %y
    %o = or.i32 %a, 256
    %xr = xor.i32 %o, %a
    %c0 = cmp_eq.i32 %xr, 256
    br %c0, shifts, fail
shifts:
    %s1 = shl.i32 5, 33
    %neg = const.i32 -16
    %s2 = shr.i32 %neg, 4
    %s3 = sar.i32 %neg, 2
    %ok1 = cmp_eq.i32 %s1, 10
    %ok2 = cmp_eq.i32 %s2, 268435455
    %ok3 = cmp_eq.i32 %s3, -4
    %p1 = and.i8 %ok1, %ok2
    %p2 = and.i8 %p1, %ok3
    br %p2, bitops, fail
bitops:
    %z = const.i32 0
    %lz0 = clz.i32 %z
    %tz0 = ctz.i32 %z
    %v = const.i32 1081344
    %lz = clz.i32 %v
    %tz = ctz.i32 %v
    %pc = popcnt.i32 4042282410
    %bs = bswap.i32 305419896
    %b_ok = cmp_eq.i32 %bs, 2018915346
    %lz0_ok = cmp_eq.i32 %lz0, 32
    %tz0_ok = cmp_eq.i32 %tz0, 32
    %b1 = and.i8 %b_ok, %lz0_ok
    %b2 = and.i8 %b1, %tz0_ok
    br %b2, finish, fail
finish:
    %sum1 = add.i32 %lz, %tz
    %sum2 = add.i32 %sum1, %pc
    %c = cmp_eq.i32 %sum2, 42
    br %c, ok(%sum2), fail
ok (%s: i32):
    %res = add.i32 %s, 35
    ret %res
fail:
    trap
.endproc
