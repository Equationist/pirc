; WASM64 smoke test: i128 hidden sret return + 8-byte slot varargs (i32, i64, ptr, f64).
.target "wasm64-unknown-unknown"

.data @g_magic, i32, align 4
    .i32 19
.enddata

.proc @make_i128 (%lo: i64, %hi: i64) : i128, cc "c", noinline
entry:
    %a = zext.i128 %lo
    %b = zext.i128 %hi
    %sh = shl.i128 %b, 64
    %r = or.i128 %a, %sh
    ret %r
.endproc

.proc @sum_va (%tag: i32, ...) : i64, cc "c", noinline
entry:
    %ap = alloca va_list
    va_start %ap
    %a = va_arg.i32 %ap
    %b = va_arg.i64 %ap
    %p = va_arg.ptr %ap
    %d = va_arg.f64 %ap
    va_end %ap
    %pv = load.i32 %p, align 4
    %a64 = sext.i64 %a
    %pv64 = sext.i64 %pv
    %d64 = fptosi.i64 %d
    %t64 = sext.i64 %tag
    %s1 = add.i64 %t64, %a64
    %s2 = add.i64 %s1, %b
    %s3 = add.i64 %s2, %pv64
    %s4 = add.i64 %s3, %d64
    ret %s4
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    ; 1. i128 hidden sret return on wasm64
    %x = call @make_i128(123456789, 987654321)
    %lo = trunc.i64 %x
    %hi128 = shr.i128 %x, 64
    %hi = trunc.i64 %hi128
    %ok_lo = cmp_eq.i64 %lo, 123456789
    %ok_hi = cmp_eq.i64 %hi, 987654321
    %ok1 = and.i8 %ok_lo, %ok_hi
    br %ok1, chk_va, fail

chk_va:
    ; 2. 8-byte vararg slots: tag=3, a=-5 (i32), b=10000000000 (i64), p=@g_magic (*p=19), d=25.0
    ; sum = 3 + (-5) + 10000000000 + 19 + 25 = 10000000042
    %gp = addr @g_magic
    %neg5 = const.i32 -5
    %big = const.i64 10000000000
    %f25 = const.f64 25.0
    %vs = call @sum_va(3, %neg5: i32, %big: i64, %gp: ptr, %f25: f64)
    %ok2 = cmp_eq.i64 %vs, 10000000042
    br %ok2, ok, fail

ok:
    ret 0
fail:
    ret 1
.endproc
