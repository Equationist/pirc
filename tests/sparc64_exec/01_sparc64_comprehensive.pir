// Comprehensive SPARCv9 64-bit Big-Endian (+2047 stack bias, window spill/fill,
// slot-indexed FP args, casx/cas hardware atomics, i64/i128, multi-reg ret, variadics) test.
target "sparc64-unknown-elf"

type @S32 = { i64, i64, i64, i64 }
type @S40 = { i64, i64, i64, i64, i64 }

@g_atom32 = global i32 = 100, align 4
@g_atom64 = global i64 = 1000000000000, align 8

// Deep recursion (20 frames) to exercise SPARCv9 spill_0_normal & fill_0_normal!
func @deep_sum(%n: i64) -> i64 cc "c" [nounwind] {
.entry:
    %is_zero = cmp_le_s.i64 %n, 0
    br %is_zero, .base, .rec
.base:
    ret 0
.rec:
    %nm1 = sub.i64 %n, 1 [wrap]
    %sub = call @deep_sum(%nm1)
    %res = add.i64 %sub, %n [wrap]
    ret %res
}

// 9 mixed int/float/double args testing slot-indexed %o0..%o5, %f3/%f4/%f9/%f10/%f15/%f16 & stack slot 6!
func @mix9(%a: i32, %b: f32, %c: f64, %d: i32, %e: f32, %f: f64, %g: i32, %h: f32, %i: f64) -> i64 cc "c" [nounwind] {
.entry:
    %a64 = sext.i64 %a
    %d64 = sext.i64 %d
    %g64 = sext.i64 %g
    %b64 = fptosi.i64 %b [sat]
    %c64 = fptosi.i64 %c [sat]
    %e64 = fptosi.i64 %e [sat]
    %f64 = fptosi.i64 %f [sat]
    %h64 = fptosi.i64 %h [sat]
    %i64 = fptosi.i64 %i [sat]
    %s0 = add.i64 %a64, %b64 [wrap]
    %s1 = add.i64 %s0, %c64 [wrap]
    %s2 = add.i64 %s1, %d64 [wrap]
    %s3 = add.i64 %s2, %e64 [wrap]
    %s4 = add.i64 %s3, %f64 [wrap]
    %s5 = add.i64 %s4, %g64 [wrap]
    %s6 = add.i64 %s5, %h64 [wrap]
    %s7 = add.i64 %s6, %i64 [wrap]
    ret %s7
}

func @make_s32(%out: retbuf(@S32), %a: i64, %b: i64, %c: i64, %d: i64) -> void cc "c" [nounwind] {
.entry:
    %p0 = field_ptr @S32, %out, 0
    %p1 = field_ptr @S32, %out, 1
    %p2 = field_ptr @S32, %out, 2
    %p3 = field_ptr @S32, %out, 3
    store.i64 %a, %p0, align 8
    store.i64 %b, %p1, align 8
    store.i64 %c, %p2, align 8
    store.i64 %d, %p3, align 8
    ret
}

func @make_s40(%out: retbuf(@S40), %v: i64) -> void cc "c" [nounwind] {
.entry:
    %p0 = field_ptr @S40, %out, 0
    %p1 = field_ptr @S40, %out, 1
    %p2 = field_ptr @S40, %out, 2
    %p3 = field_ptr @S40, %out, 3
    %p4 = field_ptr @S40, %out, 4
    store.i64 %v, %p0, align 8
    %v1 = add.i64 %v, 1 [wrap]
    store.i64 %v1, %p1, align 8
    %v2 = add.i64 %v, 2 [wrap]
    store.i64 %v2, %p2, align 8
    %v3 = add.i64 %v, 3 [wrap]
    store.i64 %v3, %p3, align 8
    %v4 = add.i64 %v, 4 [wrap]
    store.i64 %v4, %p4, align 8
    ret
}

func @va_sum(%n: i32, ...) -> i64 cc "c" [nounwind] {
.entry:
    %ap = alloca va_list
    va_start %ap
    jmp .loop(0, 0)
.loop(%i: i32, %acc: i64):
    %done = cmp_ge_s.i32 %i, %n
    br %done, .exit, .body
.body:
    %v    = va_arg.i64 %ap
    %nacc = add.i64 %acc, %v [wrap]
    %ni   = add.i32 %i, 1 [wrap]
    jmp .loop(%ni, %nacc)
.exit:
    va_end %ap
    ret %acc
}

export func @main() -> i32 cc "c" [nounwind] {
.entry:
    // 1. Big-endian 64-bit byte order check on 0x0102030405060708
    %be_slot = alloca i64, align 8
    store.i64 72623859790382856, %be_slot, align 8
    %b0 = load.i8 %be_slot, align 1
    %p7 = ptr_add.i64 %be_slot, 7
    %b7 = load.i8 %p7, align 1
    %ok_b0 = cmp_eq.i8 %b0, 1
    %ok_b7 = cmp_eq.i8 %b7, 8
    %ok_be = and.i8 %ok_b0, %ok_b7
    br %ok_be, .chk_win, .fail1

.chk_win:
    // 2. Deep recursion (20 frames -> spill_0_normal + fill_0_normal!) + 9 mixed args
    %ds = call @deep_sum(20)
    %m9 = call @mix9(1, 2.0: f32, 3.0: f64, 4, 5.0: f32, 6.0: f64, 7, 8.0: f32, 9.0: f64)
    %ok_ds = cmp_eq.i64 %ds, 210
    %ok_m9 = cmp_eq.i64 %m9, 45
    %ok_w  = and.i8 %ok_ds, %ok_m9
    br %ok_w, .chk_agg, .fail2

.chk_agg:
    // 3. 32B multi-reg return (%o0..%o3) + 40B sret return
    %s32 = alloca @S32, align 8
    call @make_s32(%s32, 10, 20, 30, 40)
    %q0 = field_ptr @S32, %s32, 0
    %q3 = field_ptr @S32, %s32, 3
    %v0 = load.i64 %q0, align 8
    %v3 = load.i64 %q3, align 8
    %s40 = alloca @S40, align 8
    call @make_s40(%s40, 100)
    %r0 = field_ptr @S40, %s40, 0
    %r4 = field_ptr @S40, %s40, 4
    %w0 = load.i64 %r0, align 8
    %w4 = load.i64 %r4, align 8
    %ok_a1 = cmp_eq.i64 %v0, 10
    %ok_a2 = cmp_eq.i64 %v3, 40
    %ok_a3 = cmp_eq.i64 %w0, 100
    %ok_a4 = cmp_eq.i64 %w4, 104
    %at1 = and.i8 %ok_a1, %ok_a2
    %at2 = and.i8 %ok_a3, %ok_a4
    %ok_a = and.i8 %at1, %at2
    br %ok_a, .chk_atom, .fail3

.chk_atom:
    // 4. Hardware cas (32-bit) & casx (64-bit) atomics!
    %ap32 = const.ptr @g_atom32
    %old32 = atomic_rmw.add.i32 %ap32, 23 [seq_cst]
    %cas32_old, %cas32_ok = atomic_cmpxchg.i32 %ap32, 123, 200 [seq_cst, seq_cst]
    %ap64 = const.ptr @g_atom64
    %old64 = atomic_rmw.add.i64 %ap64, 5000000000 [seq_cst]
    %cas64_old, %cas64_ok = atomic_cmpxchg.i64 %ap64, 1005000000000, 2000000000000 [seq_cst, seq_cst]
    %v64 = atomic_load.i64 %ap64 [seq_cst]
    %c1 = cmp_eq.i32 %old32, 100
    %c2 = and.i8 %c1, %cas32_ok
    %c3 = cmp_eq.i64 %old64, 1000000000000
    %c4 = and.i8 %c3, %cas64_ok
    %c5 = cmp_eq.i64 %v64, 2000000000000
    %ct1 = and.i8 %c2, %c4
    %ct2 = and.i8 %ct1, %c5
    br %ct2, .chk_va, .fail4

.chk_va:
    // 5. Variadic sum spanning %i0..%i5 home + stack overflow [%fp+2223+]
    %vs = call @va_sum(8, 10: i64, 20: i64, 30: i64, 40: i64, 50: i64, 60: i64, 70: i64, 80: i64)
    %ok_va = cmp_eq.i64 %vs, 360
    br %ok_va, .pass, .fail5

.pass:  ret 0
.fail1: ret 1
.fail2: ret 2
.fail3: ret 3
.fail4: ret 4
.fail5: ret 5
}
