target "aarch64-apple-darwin"

extern func @abort() -> void cc "c" noreturn

@exc_obj = data align 8 { i64 77 }
@g_val   = global i32 = 10, align 4

sig @DivModSig = (i64, i64) -> (i64, i64)
sig @BigSig    = (i64) -> (i64, i64, i64, i64, i64)

func @divmod(%a: i64, %b: i64) -> (i64, i64) noinline nounwind {
.entry:
    %q = div_s.i64 %a, %b
    %r = rem_s.i64 %a, %b
    ret %q, %r
}

func @mixed4(%x: i64, %y: f64) -> (i64, f64, i32, f32) noinline nounwind {
.entry:
    %a = add.i64 %x, 100
    %b = fadd.f64 %y, 2.5
    %c = trunc.i32 %x
    %d = fptrunc.f32 %y
    ret %a, %b, %c, %d
}

func @quint(%x: i64) -> (i64, i64, i64, i64, i64) noinline nounwind {
.entry:
    %a = add.i64 %x, 1
    %b = add.i64 %x, 2
    %c = add.i64 %x, 3
    %d = add.i64 %x, 4
    %e = add.i64 %x, 5
    ret %a, %b, %c, %d, %e
}

func @wide_pair(%x: i64) -> (i128, i64) noinline nounwind {
.entry:
    %w0 = zext.i128 %x
    %w1 = shl.i128 %w0, 40
    %w2 = add.i128 %w1, 13
    %s  = add.i64 %x, 7
    ret %w2, %s
}

func @checked_divmod(%a: i64, %b: i64) -> (i64, i64) noinline {
.entry:
    %z = cmp_eq.i64 %b, 0
    br %z, .throw_bb, .ok_bb
.throw_bb:
    %ep = addr @exc_obj
    resume %ep
.ok_bb:
    %q = div_s.i64 %a, %b
    %r = rem_s.i64 %a, %b
    ret %q, %r
}

func @read_global() -> i32 noinline readonly nounwind {
.entry:
    %gp = addr @g_val
    %v  = load.i32 %gp, align 4
    ret %v
}

func @va_sum_f64(%n: i32, ...) -> i32 cc "c" noinline {
.entry:
    %ap = alloca va_list
    va_start %ap
    %d0 = va_arg.f64 %ap
    %d1 = va_arg.f64 %ap
    va_end %ap
    %sum = fadd.f64 %d0, %d1
    %res = fptosi.i32 %sum
    ret %res
}

export func @main() -> i32 cc "c" {
.entry:
    // 1. Native 2-value return (direct + indirect)
    %q, %r = call @divmod(47, 5)
    %ok1a = cmp_eq.i64 %q, 9
    %ok1b = cmp_eq.i64 %r, 2
    %ok1  = and.i8 %ok1a, %ok1b
    br %ok1, .s2, .fail1

.s2:
    %fp = addr @divmod
    %q2, %r2 = call_indirect @DivModSig, %fp(100, 7)
    %ok2a = cmp_eq.i64 %q2, 14
    %ok2b = cmp_eq.i64 %r2, 2
    %ok2  = and.i8 %ok2a, %ok2b
    br %ok2, .s3, .fail2

.s3:
    // 2. 4-value mixed GP+FP return (native on ARM64, spilled on 2-reg/1-reg targets)
    %m0, %m1, %m2, %m3 = call @mixed4(23, 4.0)
    %m1i = fptosi.i64 %m1
    %m3i = fptosi.i32 %m3
    %ok3a = cmp_eq.i64 %m0, 123
    %ok3b = cmp_eq.i64 %m1i, 6
    %ok3c = cmp_eq.i32 %m2, 23
    %ok3d = cmp_eq.i32 %m3i, 4
    %ok3ab = and.i8 %ok3a, %ok3b
    %ok3cd = and.i8 %ok3c, %ok3d
    %ok3   = and.i8 %ok3ab, %ok3cd
    br %ok3, .s4, .fail3

.s4:
    // 3. 5-value return (spilled on ALL targets; direct + indirect)
    %a, %b, %c, %d, %e = call @quint(10)
    %bp = addr @quint
    %a2, %b2, %c2, %d2, %e2 = call_indirect @BigSig, %bp(20)
    %sum5 = add.i64 %a, %b
    %sum5b = add.i64 %sum5, %c
    %sum5c = add.i64 %sum5b, %d
    %sum5d = add.i64 %sum5c, %e
    %sum5e = add.i64 %sum5d, %a2
    %sum5f = add.i64 %sum5e, %e2
    // (11+12+13+14+15) + 21 + 25 = 65 + 46 = 111
    %ok4 = cmp_eq.i64 %sum5f, 111
    br %ok4, .s5, .fail4

.s5:
    // 4. Non-native (i128, i64) multi-value return
    %w, %s = call @wide_pair(5)
    %whi = shr.i128 %w, 40
    %whi64 = trunc.i64 %whi
    %wlo64 = trunc.i64 %w
    %wlo_m = and.i64 %wlo64, 255
    %ok5a = cmp_eq.i64 %whi64, 5
    %ok5b = cmp_eq.i64 %wlo_m, 13
    %ok5c = cmp_eq.i64 %s, 12
    %ok5ab = and.i8 %ok5a, %ok5b
    %ok5 = and.i8 %ok5ab, %ok5c
    br %ok5, .s6, .fail5

.s6:
    // 5. Multi-value invoke (non-throwing + throwing)
    invoke @checked_divmod(53, 6) then .inv_ok(ret.0, ret.1) unwind .fail6(exn)

.inv_ok(%iq: i64, %ir: i64):
    %ok6a = cmp_eq.i64 %iq, 8
    %ok6b = cmp_eq.i64 %ir, 5
    %ok6  = and.i8 %ok6a, %ok6b
    br %ok6, .s7, .fail6b

.s7:
    invoke @checked_divmod(10, 0) then .fail7(ret.0, ret.1) unwind .caught(exn)

.caught(%ex: ptr):
    %exv = load.i64 %ex, align 8
    %ok7 = cmp_eq.i64 %exv, 77
    br %ok7, .s8, .fail7b

.s8:
    // 6. readonly nounwind + variadic f32 -> f64 promotion in cabi.c
    %dead_ro = call @read_global()
    %live_ro = call @read_global()
    %f1 = const.f32 12.25
    %f2 = const.f32 7.75
    %vs = call @va_sum_f64(2, %f1: f32, %f2: f32)
    %tot = add.i32 %live_ro, %vs
    %ok8 = cmp_eq.i32 %tot, 30
    br %ok8, .pass, .fail8

.pass:
    ret 0
.fail1:
    ret 1
.fail2:
    ret 2
.fail3:
    ret 3
.fail4:
    ret 4
.fail5:
    ret 5
.fail6(%e6: ptr):
    ret 6
.fail6b:
    ret 7
.fail7(%z0: i64, %z1: i64):
    ret 8
.fail7b:
    ret 9
.fail8:
    ret 10
}
