// Comprehensive SPARCv8 32-bit Big-Endian (register windows, overflow/underflow,
// FPU, ldstub atomics, >6 args, retbuf+unimp, byval, variadic, dense switch) test.
target "sparc-unknown-elf"

type @Big = { i32, i32, i32, i32 }

@g_atom32 = global i32 = 100, align 4
@g_atom64 = global i64 = 1000000000000, align 8

// Deep recursion (>12 frames) to exercise SPARCv8 register window overflow & underflow traps!
func @deep_sum(%n: i32) -> i32 cc "c" [nounwind] {
.entry:
    %is_zero = cmp_le_s.i32 %n, 0
    br %is_zero, .base, .rec
.base:
    ret 0
.rec:
    %nm1 = sub.i32 %n, 1 [wrap]
    %sub = call @deep_sum(%nm1)
    %res = add.i32 %sub, %n [wrap]
    ret %res
}

// 9 integer arguments (6 in %i0..%i5, 3 on stack [%fp+92..100])
func @sum9(%a: i32, %b: i32, %c: i32, %d: i32, %e: i32, %f: i32, %g: i32, %h: i32, %i: i32) -> i32 cc "c" [nounwind] {
.entry:
    %s0 = add.i32 %a, %b [wrap]
    %s1 = add.i32 %s0, %c [wrap]
    %s2 = add.i32 %s1, %d [wrap]
    %s3 = add.i32 %s2, %e [wrap]
    %s4 = add.i32 %s3, %f [wrap]
    %s5 = add.i32 %s4, %g [wrap]
    %s6 = add.i32 %s5, %h [wrap]
    %s7 = add.i32 %s6, %i [wrap]
    ret %s7
}

func @make_big(%out: retbuf(@Big), %a: i32, %b: i32, %c: i32, %d: i32) -> void cc "c" [nounwind] {
.entry:
    %p0 = field_ptr @Big, %out, 0
    %p1 = field_ptr @Big, %out, 1
    %p2 = field_ptr @Big, %out, 2
    %p3 = field_ptr @Big, %out, 3
    store.i32 %a, %p0, align 4
    store.i32 %b, %p1, align 4
    store.i32 %c, %p2, align 4
    store.i32 %d, %p3, align 4
    ret
}

func @sum_big(%b: byval(@Big)) -> i32 cc "c" [nounwind] {
.entry:
    %p0 = field_ptr @Big, %b, 0
    %p1 = field_ptr @Big, %b, 1
    %p2 = field_ptr @Big, %b, 2
    %p3 = field_ptr @Big, %b, 3
    %v0 = load.i32 %p0, align 4
    %v1 = load.i32 %p1, align 4
    %v2 = load.i32 %p2, align 4
    %v3 = load.i32 %p3, align 4
    %s0 = add.i32 %v0, %v1 [wrap]
    %s1 = add.i32 %v2, %v3 [wrap]
    %s  = add.i32 %s0, %s1 [wrap]
    ret %s
}

func @fp_math(%a: f64, %b: f64, %c: f32) -> i32 cc "c" [nounwind] {
.entry:
    %sum  = fadd.f64 %a, %b
    %c64  = fpext.f64 %c
    %prod = fmul.f64 %sum, %c64
    %half = const.f64 0.125
    %res  = fmul.f64 %prod, %half
    %r    = fptosi.i32 %res [sat]
    ret %r
}

func @va_sum(%n: i32, ...) -> i32 cc "c" [nounwind] {
.entry:
    %ap = alloca va_list
    va_start %ap
    jmp .loop(0, 0)
.loop(%i: i32, %acc: i32):
    %done = cmp_ge_s.i32 %i, %n
    br %done, .exit, .body
.body:
    %v    = va_arg.i32 %ap
    %nacc = add.i32 %acc, %v [wrap]
    %ni   = add.i32 %i, 1 [wrap]
    jmp .loop(%ni, %nacc)
.exit:
    va_end %ap
    ret %acc
}

export func @main() -> i32 cc "c" [nounwind] {
.entry:
    // 1. Big-endian byte order check on 0x11223344
    %be_slot = alloca i32, align 4
    store.i32 287454020, %be_slot, align 4
    %b0 = load.i8 %be_slot, align 1
    %be1 = ptr_add.i32 %be_slot, 3
    %b3 = load.i8 %be1, align 1
    %ok_be0 = cmp_eq.i8 %b0, 17
    %ok_be3 = cmp_eq.i8 %b3, 68
    %ok_be  = and.i8 %ok_be0, %ok_be3
    br %ok_be, .chk_win, .fail1

.chk_win:
    // 2. Deep recursion (20 frames -> multiple window overflows & underflows!)
    // sum(1..20) = 210
    %ds = call @deep_sum(20)
    %s9 = call @sum9(1, 2, 3, 4, 5, 6, 7, 8, 9)
    %ok_ds = cmp_eq.i32 %ds, 210
    %ok_s9 = cmp_eq.i32 %s9, 45
    %ok_w  = and.i8 %ok_ds, %ok_s9
    br %ok_w, .chk_agg, .fail2

.chk_agg:
    // 3. retbuf (unimp) + byval (hidden pointer) aggregate passing
    %big = alloca @Big, align 4
    call @make_big(%big, 3, 7, 11, 19)
    %sb = call @sum_big(%big)
    %ok_sb = cmp_eq.i32 %sb, 40
    br %ok_sb, .chk_fp, .fail3

.chk_fp:
    // 4. SPARCv8 FPU f32/f64 in GP arg regs + fpext + fptosi
    %a = const.f64 12.5
    %b = const.f64 3.5
    %c = const.f32 4.0
    %fr = call @fp_math(%a, %b, %c)
    %ok_fp = cmp_eq.i32 %fr, 8
    br %ok_fp, .chk_i64, .fail4

.chk_i64:
    // 5. 64-bit arithmetic & division
    %x64 = const.i64 1000000000000
    %y64 = const.i64 7
    %q64 = div_s.i64 %x64, %y64 [wrap]
    %r64 = rem_s.i64 %x64, %y64 [wrap]
    %re  = mul.i64 %q64, %y64 [wrap]
    %re2 = add.i64 %re, %r64 [wrap]
    %ok_64 = cmp_eq.i64 %re2, %x64
    br %ok_64, .chk_atom, .fail5

.chk_atom:
    // 6. ldstub spinlock atomic RMW & CMPXCHG + 64-bit atomic
    %ap32 = const.ptr @g_atom32
    %old32 = atomic_rmw.add.i32 %ap32, 23 [seq_cst]
    %old32_ok = cmp_eq.i32 %old32, 100
    %cas_old, %cas_ok = atomic_cmpxchg.i32 %ap32, 123, 200 [seq_cst, seq_cst]
    %c1 = and.i8 %old32_ok, %cas_ok
    %v32 = atomic_load.i32 %ap32 [seq_cst]
    %c2 = cmp_eq.i32 %v32, 200
    %c3 = and.i8 %c1, %c2
    br %c3, .chk_va, .fail6

.chk_va:
    // 7. Variadic sum (spans %i0..%i5 home + stack overflow [%fp+92+])
    %vs = call @va_sum(8, 1: i32, 2: i32, 3: i32, 4: i32, 5: i32, 6: i32, 7: i32, 8: i32)
    %ok_va = cmp_eq.i32 %vs, 36
    br %ok_va, .chk_sw, .fail7

.chk_sw:
    // 8. Dense switch jump table
    jmp .sw_loop(0, 0)
.sw_loop(%k: i32, %acc: i32):
    %sdone = cmp_ge_s.i32 %k, 6
    br %sdone, .sw_check(%acc), .sw_body
.sw_body:
    switch.i32 %k, default .sw_def [
        0 -> .sw_c0,
        1 -> .sw_c1,
        2 -> .sw_c2,
        3 -> .sw_c3,
        4 -> .sw_c4
    ]
.sw_c0: jmp .sw_next(10)
.sw_c1: jmp .sw_next(20)
.sw_c2: jmp .sw_next(30)
.sw_c3: jmp .sw_next(40)
.sw_c4: jmp .sw_next(50)
.sw_def: jmp .sw_next(5)
.sw_next(%addv: i32):
    %na = add.i32 %acc, %addv [wrap]
    %nk = add.i32 %k, 1 [wrap]
    jmp .sw_loop(%nk, %na)

.sw_check(%tot: i32):
    %ok_sw = cmp_eq.i32 %tot, 155
    br %ok_sw, .pass, .fail8

.pass:  ret 0
.fail1: ret 1
.fail2: ret 2
.fail3: ret 3
.fail4: ret 4
.fail5: ret 5
.fail6: ret 6
.fail7: ret 7
.fail8: ret 8
}
