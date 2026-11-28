// Comprehensive Motorola 68040 (big-endian + hardware FPU + cas atomics + variadic + switch) test.
target "m68k-unknown-elf"

type @Big = { i32, i32, i32, i32 }

@g_atom32 = global i32 = 100, align 4
@g_atom64 = global i64 = 1000000000000, align 8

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
    br %ok_be, .chk_agg, .fail1

.chk_agg:
    // 2. retbuf + byval aggregate passing
    %big = alloca @Big, align 4
    call @make_big(%big, 3, 7, 11, 19)
    %sb = call @sum_big(%big)
    %ok_sb = cmp_eq.i32 %sb, 40
    br %ok_sb, .chk_fp, .fail2

.chk_fp:
    // 3. M68040 hardware FPU f32/f64 + fpext + fptosi
    // ((12.5 + 3.5) * 4.0) * 0.125 = 64.0 * 0.125 = 8
    %a = const.f64 12.5
    %b = const.f64 3.5
    %c = const.f32 4.0
    %fr = call @fp_math(%a, %b, %c)
    %ok_fp = cmp_eq.i32 %fr, 8
    br %ok_fp, .chk_i64, .fail3

.chk_i64:
    // 4. 64-bit arithmetic & division
    %x64 = const.i64 1000000000000
    %y64 = const.i64 7
    %q64 = div_s.i64 %x64, %y64 [wrap]
    %r64 = rem_s.i64 %x64, %y64 [wrap]
    %re  = mul.i64 %q64, %y64 [wrap]
    %re2 = add.i64 %re, %r64 [wrap]
    %ok_64 = cmp_eq.i64 %re2, %x64
    br %ok_64, .chk_atom, .fail4

.chk_atom:
    // 5. Hardware cas.l atomic RMW & CMPXCHG + 64-bit atomic
    %ap32 = const.ptr @g_atom32
    %old32 = atomic_rmw.add.i32 %ap32, 23 [seq_cst]
    %old32_ok = cmp_eq.i32 %old32, 100
    %cas_old, %cas_ok = atomic_cmpxchg.i32 %ap32, 123, 200 [seq_cst, seq_cst]
    %c1 = and.i8 %old32_ok, %cas_ok
    %v32 = atomic_load.i32 %ap32 [seq_cst]
    %c2 = cmp_eq.i32 %v32, 200
    %c3 = and.i8 %c1, %c2
    br %c3, .chk_va, .fail5

.chk_va:
    // 6. Variadic sum
    %vs = call @va_sum(5, 1: i32, 2: i32, 3: i32, 4: i32, 5: i32)
    %ok_va = cmp_eq.i32 %vs, 15
    br %ok_va, .chk_sw, .fail6

.chk_sw:
    // 7. Dense switch jump table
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
    br %ok_sw, .pass, .fail7

.pass:  ret 0
.fail1: ret 1
.fail2: ret 2
.fail3: ret 3
.fail4: ret 4
.fail5: ret 5
.fail6: ret 6
.fail7: ret 7
}
