; PowerPC 64-bit Big-Endian (ELFv2) smoke test 03:
; Exception unwind (invoke/throw/catch preserving GP/FP/VSX), TLS globals, and varargs.

.target "powerpc64-unknown-elf"

.tls @t_counter, i64, align 8
    .i64 40
.enddata

.type @S3, struct
    .field i8
    .field i8
    .field i8
.endtype

.proc @maybe_throw (%flag: i32) : i64, cc "c"
entry:
    %c = cmp_ne.i32 %flag, 0
    br %c, do_throw, ok
do_throw:
    %tp = addr @t_counter
    %tv = load.i64 %tp, align 8
    %ntv = add.i64 %tv, 2
    store.i64 %ntv, %tp, align 8
    %p = inttoptr.ptr %ntv
    resume %p
ok:
    ret 777
.endproc

.proc @va_sum_be (%n: i32, ...) : i64, cc "c", nounwind
entry:
    %ap = alloca va_list
    va_start %ap
    %a = va_arg.i32 %ap
    %b3 = alloca @S3
    va_arg_buf @S3, %b3, %ap
    %d = va_arg.f64 %ap
    va_end %ap
    %p0 = field_ptr @S3, %b3, 0
    %p1 = field_ptr @S3, %b3, 1
    %p2 = field_ptr @S3, %b3, 2
    %v0 = load.i8 %p0, align 1
    %v1 = load.i8 %p1, align 1
    %v2 = load.i8 %p2, align 1
    %n64 = sext.i64 %n
    %a64 = sext.i64 %a
    %u0 = zext.i64 %v0
    %u1 = zext.i64 %v1
    %u2 = zext.i64 %v2
    %d64 = fptosi.i64 %d
    %s0 = add.i64 %n64, %a64
    %s1 = add.i64 %s0, %u0
    %s2 = add.i64 %s1, %u1
    %s3 = add.i64 %s2, %u2
    %s4 = add.i64 %s3, %d64
    ret %s4
.endproc

.proc export @main () : i32, cc "c"
entry:
    %keep_v = splat.v4i32 123
    %keep_f = const.f64 9.5
    invoke @maybe_throw(0), then ok1(ret), unwind bad1(exn)
bad1 (%e1: ptr):
    ret 1
ok1 (%r1: i64):
    %c1 = cmp_eq.i64 %r1, 777
    br %c1, step2, f2
f2:
    ret 2
step2:
    invoke @maybe_throw(1), then bad2(ret), unwind caught(exn)
bad2 (%r2: i64):
    ret 3
caught (%ex: ptr):
    %exi = ptrtoint.i64 %ex
    %ok_ex = cmp_eq.i64 %exi, 42
    %kv0 = extract.v4i32 %keep_v, 0
    %ok_v = cmp_eq.i32 %kv0, 123
    %ok_f = fcmp_oeq.f64 %keep_f, 9.5
    %tp = addr @t_counter
    %tv = load.i64 %tp, align 8
    %ok_t = cmp_eq.i64 %tv, 42
    %m0 = and.i8 %ok_ex, %ok_v
    %m1 = and.i8 %ok_f, %ok_t
    %ok = and.i8 %m0, %m1
    br %ok, step3, f4
f4:
    ret 4
step3:
    %s3 = alloca @S3
    %p0 = field_ptr @S3, %s3, 0
    %p1 = field_ptr @S3, %s3, 1
    %p2 = field_ptr @S3, %s3, 2
    store.i8 10, %p0, align 1
    store.i8 20, %p1, align 1
    store.i8 30, %p2, align 1
    %vr = call @va_sum_be(5, 15: i32, %s3: byval(@S3), 25.0: f64)
    %ok5 = cmp_eq.i64 %vr, 105
    br %ok5, done, f5
f5:
    ret 5
done:
    ret 0
.endproc
