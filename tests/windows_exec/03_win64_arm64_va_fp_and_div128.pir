.target "aarch64-pc-windows-msvc"

.proc @va_9f64 (%f0: f64, %f1: f64, %f2: f64, %f3: f64, %f4: f64, %f5: f64, %f6: f64, %f7: f64, %f8: f64, ...) : i64, cc "c", nounwind, noinline
e:
    %ap = alloca va_list
    va_start %ap
    %v0 = va_arg.i64 %ap
    %v1 = va_arg.i64 %ap
    %v2 = va_arg.i64 %ap
    %v3 = va_arg.i64 %ap
    %v4 = va_arg.i64 %ap
    %v5 = va_arg.i64 %ap
    %v6 = va_arg.i64 %ap
    %v7 = va_arg.i64 %ap
    %v8 = va_arg.i64 %ap
    va_end %ap
    %f0i = fptosi.i64 %f0
    %f7i = fptosi.i64 %f7
    %f8i = fptosi.i64 %f8
    %t0 = add.i64 %f0i, %f7i
    %t1 = add.i64 %t0, %f8i
    %t2 = add.i64 %t1, %v0
    %s = add.i64 %t2, %v8
    ret %s
.endproc

.proc @va_3f64 (%f0: f64, %f1: f64, %f2: f64, ...) : i64, cc "c", nounwind, noinline
e:
    %ap = alloca va_list
    va_start %ap
    %v0 = va_arg.i64 %ap
    %v1 = va_arg.f64 %ap
    va_end %ap
    %f2i = fptosi.i64 %f2
    %v1i = fptosi.i64 %v1
    %t = add.i64 %f2i, %v0
    %s = add.i64 %t, %v1i
    ret %s
.endproc

.proc @divrem128 (%a: i128, %b: i128) : i32, nounwind, noinline
e:
    %qs = div_s.i128 %a, %b
    %rs = rem_s.i128 %a, %b
    %qu = div_u.i128 %a, %b
    %ru = rem_u.i128 %a, %b
    %q32 = trunc.i32 %qs
    %r32 = trunc.i32 %rs
    %qu32 = trunc.i32 %qu
    %ru32 = trunc.i32 %ru
    %s0 = add.i32 %q32, %r32
    %s1 = add.i32 %qu32, %ru32
    %s = add.i32 %s0, %s1
    ret %s
.endproc

.proc export @main () : i32
e:
    %r1 = call @va_9f64(1.0: f64, 2.0: f64, 3.0: f64, 4.0: f64, 5.0: f64, 6.0: f64, 7.0: f64, 8.0: f64, 9.0: f64, 10: i64, 11: i64, 12: i64, 13: i64, 14: i64, 15: i64, 16: i64, 17: i64, 42: i64)
    %ok1 = cmp_eq.i64 %r1, 70
    br %ok1, check_va3, fail(1)
check_va3:
    %r2 = call @va_3f64(1.0: f64, 2.0: f64, 3.0: f64, 20: i64, 7.0: f64)
    %ok2 = cmp_eq.i64 %r2, 30
    br %ok2, check_div128, fail(2)
check_div128:
    %a = const.i128 100
    %b = const.i128 7
    %r3 = call @divrem128(%a, %b)
    %ok3 = cmp_eq.i32 %r3, 32
    br %ok3, ok, fail(3)
ok:
    ret 0
fail (%code: i32):
    ret %code
.endproc
