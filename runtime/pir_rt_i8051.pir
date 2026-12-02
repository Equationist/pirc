// Copyright (c) 2026 Ummon Karpe
// SPDX-License-Identifier: BSD-3-Clause
//
// Freestanding PIR runtime library for bare-metal Intel 8051 (i8051-unknown-elf),
// compiled directly by pirc itself!

target "i8051-unknown-elf"

extern func @__pir_i8051_putc(%ch: i16) -> void cc "c" nounwind
extern func @__pir_i8051_exit(%code: i16) -> void cc "c" noreturn
extern func @__pir_longjmp(%jb: ptr, %val: i16) -> void cc "c" noreturn

weak @__pir_exc_head = tls ptr = 0, align 2
@__heap_buf          = global [4096 x i8] = zeroinit, align 2
@_heap_cur           = global i16 = 0, align 2
@_hex_lo             = data align 1 { "0123456789abcdef", 0 }
@_hex_hi             = data align 1 { "0123456789ABCDEF", 0 }
@_str_nan            = data align 1 { "nan", 0 }
@_str_inf            = data align 1 { "inf", 0 }
@_str_null           = data align 1 { "(null)", 0 }

// =========================================================================
// 32-bit Unsigned/Signed Div/Mod/Mul
// =========================================================================

func @_u32_divmod(%a: i32, %b: i32, %q_out: ptr, %r_out: ptr) -> void nounwind {
.entry:
    jmp .loop(31, 0, 0)

.loop(%bit: i16, %q: i32, %r: i32):
    %done = cmp_lt_s.i16 %bit, 0
    br %done, .finish, .body

.body:
    %r1   = shl.i32 %r, 1 [mask]
    %b32  = zext.i32 %bit
    %sh   = shr.i32 %a, %b32 [mask]
    %abit = and.i32 %sh, 1
    %r2   = or.i32 %r1, %abit
    %ge   = cmp_ge_u.i32 %r2, %b
    br %ge, .sub_b, .next(%q, %r2)

.sub_b:
    %r3   = sub.i32 %r2, %b [wrap]
    %one  = const.i32 1
    %bitm = shl.i32 %one, %b32 [mask]
    %q2   = or.i32 %q, %bitm
    jmp .next(%q2, %r3)

.next(%qn: i32, %rn: i32):
    %nb = sub.i16 %bit, 1 [wrap]
    jmp .loop(%nb, %qn, %rn)

.finish:
    store.i32 %q, %q_out, align 2
    store.i32 %r, %r_out, align 2
    ret
}

export func @__udivsi3(%a: i32, %b: i32) -> i32 cc "c" nounwind {
.entry:
    %qp = alloca i32, align 2
    %rp = alloca i32, align 2
    call @_u32_divmod(%a, %b, %qp, %rp)
    %q  = load.i32 %qp, align 2
    ret %q
}

export func @__umodsi3(%a: i32, %b: i32) -> i32 cc "c" nounwind {
.entry:
    %qp = alloca i32, align 2
    %rp = alloca i32, align 2
    call @_u32_divmod(%a, %b, %qp, %rp)
    %r  = load.i32 %rp, align 2
    ret %r
}

export func @__divsi3(%a: i32, %b: i32) -> i32 cc "c" nounwind {
.entry:
    %na  = cmp_lt_s.i32 %a, 0
    %nb  = cmp_lt_s.i32 %b, 0
    %z0  = const.i32 0
    %ma  = sub.i32 %z0, %a [wrap]
    %mb  = sub.i32 %z0, %b [wrap]
    %ua  = select.i32 %na, %ma, %a
    %ub  = select.i32 %nb, %mb, %b
    %qp  = alloca i32, align 2
    %rp  = alloca i32, align 2
    call @_u32_divmod(%ua, %ub, %qp, %rp)
    %q   = load.i32 %qp, align 2
    %neg = xor.i8 %na, %nb
    %nq  = sub.i32 %z0, %q [wrap]
    %res = select.i32 %neg, %nq, %q
    ret %res
}

export func @__modsi3(%a: i32, %b: i32) -> i32 cc "c" nounwind {
.entry:
    %na  = cmp_lt_s.i32 %a, 0
    %nb  = cmp_lt_s.i32 %b, 0
    %z0  = const.i32 0
    %ma  = sub.i32 %z0, %a [wrap]
    %mb  = sub.i32 %z0, %b [wrap]
    %ua  = select.i32 %na, %ma, %a
    %ub  = select.i32 %nb, %mb, %b
    %qp  = alloca i32, align 2
    %rp  = alloca i32, align 2
    call @_u32_divmod(%ua, %ub, %qp, %rp)
    %r   = load.i32 %rp, align 2
    %nr  = sub.i32 %z0, %r [wrap]
    %res = select.i32 %na, %nr, %r
    ret %res
}

export func @__mulsi3(%a: i32, %b: i32) -> i32 cc "c" nounwind {
.entry:
    %p = mul.i32 %a, %b [wrap]
    ret %p
}

// =========================================================================
// 64-bit Unsigned/Signed Div/Mod/Mul
// =========================================================================

func @_u64_divmod(%a: i64, %b: i64, %q_out: ptr, %r_out: ptr) -> void nounwind {
.entry:
    jmp .loop(63, 0, 0)

.loop(%bit: i16, %q: i64, %r: i64):
    %done = cmp_lt_s.i16 %bit, 0
    br %done, .finish, .body

.body:
    %r1   = shl.i64 %r, 1 [mask]
    %b64  = zext.i64 %bit
    %sh   = shr.i64 %a, %b64 [mask]
    %abit = and.i64 %sh, 1
    %r2   = or.i64 %r1, %abit
    %ge   = cmp_ge_u.i64 %r2, %b
    br %ge, .sub_b, .next(%q, %r2)

.sub_b:
    %r3   = sub.i64 %r2, %b [wrap]
    %one  = const.i64 1
    %bitm = shl.i64 %one, %b64 [mask]
    %q2   = or.i64 %q, %bitm
    jmp .next(%q2, %r3)

.next(%qn: i64, %rn: i64):
    %nb = sub.i16 %bit, 1 [wrap]
    jmp .loop(%nb, %qn, %rn)

.finish:
    store.i64 %q, %q_out, align 2
    store.i64 %r, %r_out, align 2
    ret
}

export func @__udivdi3(%a: i64, %b: i64) -> i64 cc "c" nounwind {
.entry:
    %qp = alloca i64, align 2
    %rp = alloca i64, align 2
    call @_u64_divmod(%a, %b, %qp, %rp)
    %q  = load.i64 %qp, align 2
    ret %q
}

export func @__umoddi3(%a: i64, %b: i64) -> i64 cc "c" nounwind {
.entry:
    %qp = alloca i64, align 2
    %rp = alloca i64, align 2
    call @_u64_divmod(%a, %b, %qp, %rp)
    %r  = load.i64 %rp, align 2
    ret %r
}

export func @__divdi3(%a: i64, %b: i64) -> i64 cc "c" nounwind {
.entry:
    %na  = cmp_lt_s.i64 %a, 0
    %nb  = cmp_lt_s.i64 %b, 0
    %z0  = const.i64 0
    %ma  = sub.i64 %z0, %a [wrap]
    %mb  = sub.i64 %z0, %b [wrap]
    %ua  = select.i64 %na, %ma, %a
    %ub  = select.i64 %nb, %mb, %b
    %qp  = alloca i64, align 2
    %rp  = alloca i64, align 2
    call @_u64_divmod(%ua, %ub, %qp, %rp)
    %q   = load.i64 %qp, align 2
    %neg = xor.i8 %na, %nb
    %nq  = sub.i64 %z0, %q [wrap]
    %res = select.i64 %neg, %nq, %q
    ret %res
}

export func @__moddi3(%a: i64, %b: i64) -> i64 cc "c" nounwind {
.entry:
    %na  = cmp_lt_s.i64 %a, 0
    %nb  = cmp_lt_s.i64 %b, 0
    %z0  = const.i64 0
    %ma  = sub.i64 %z0, %a [wrap]
    %mb  = sub.i64 %z0, %b [wrap]
    %ua  = select.i64 %na, %ma, %a
    %ub  = select.i64 %nb, %mb, %b
    %qp  = alloca i64, align 2
    %rp  = alloca i64, align 2
    call @_u64_divmod(%ua, %ub, %qp, %rp)
    %r   = load.i64 %rp, align 2
    %nr  = sub.i64 %z0, %r [wrap]
    %res = select.i64 %na, %nr, %r
    ret %res
}

export func @__muldi3(%a: i64, %b: i64) -> i64 cc "c" nounwind {
.entry:
    %p = mul.i64 %a, %b [wrap]
    ret %p
}

// =========================================================================
// 128-bit Division / Remainder (little-endian layout: [out+0]=lo, [out+8]=hi)
// =========================================================================

func @_u128_divmod(%out: ptr, %alo: i64, %ahi: i64, %blo: i64, %bhi: i64, %is_s: i16, %want_r: i16) -> void nounwind {
.entry:
    %z0 = const.i64 0
    %sa = cmp_lt_s.i64 %ahi, 0
    %sb = cmp_lt_s.i64 %bhi, 0
    %is_s_b = cmp_ne.i16 %is_s, 0
    %na = and.i8 %is_s_b, %sa
    %nb = and.i8 %is_s_b, %sb

    %nalo  = sub.i64 %z0, %alo [wrap]
    %acy   = cmp_ne.i64 %alo, 0
    %acy64 = zext.i64 %acy
    %nahi0 = sub.i64 %z0, %ahi [wrap]
    %nahi  = sub.i64 %nahi0, %acy64 [wrap]
    %ualo  = select.i64 %na, %nalo, %alo
    %uahi  = select.i64 %na, %nahi, %ahi

    %nblo  = sub.i64 %z0, %blo [wrap]
    %bcy   = cmp_ne.i64 %blo, 0
    %bcy64 = zext.i64 %bcy
    %nbhi0 = sub.i64 %z0, %bhi [wrap]
    %nbhi  = sub.i64 %nbhi0, %bcy64 [wrap]
    %ublo  = select.i64 %nb, %nblo, %blo
    %ubhi  = select.i64 %nb, %nbhi, %bhi

    jmp .loop(127, 0, 0, 0, 0)

.loop(%bit: i16, %qlo: i64, %qhi: i64, %rlo: i64, %rhi: i64):
    %done = cmp_lt_s.i16 %bit, 0
    br %done, .finish(%qlo, %qhi, %rlo, %rhi), .body

.body:
    %rhi1    = shl.i64 %rhi, 1 [mask]
    %rlo_top = shr.i64 %rlo, 63 [mask]
    %rhi2    = or.i64 %rhi1, %rlo_top
    %rlo1    = shl.i64 %rlo, 1 [mask]

    %ge64 = cmp_ge_s.i16 %bit, 64
    %b64  = zext.i64 %bit
    %bm64 = sub.i64 %b64, 64 [wrap]
    %ah_s = shr.i64 %uahi, %bm64 [mask]
    %al_s = shr.i64 %ualo, %b64 [mask]
    %asrc = select.i64 %ge64, %ah_s, %al_s
    %abit = and.i64 %asrc, 1
    %rlo2 = or.i64 %rlo1, %abit

    %gt_hi = cmp_gt_u.i64 %rhi2, %ubhi
    %eq_hi = cmp_eq.i64 %rhi2, %ubhi
    %ge_lo = cmp_ge_u.i64 %rlo2, %ublo
    %eq_ge = and.i8 %eq_hi, %ge_lo
    %can_s = or.i8 %gt_hi, %eq_ge
    br %can_s, .do_sub, .step(%qlo, %qhi, %rlo2, %rhi2)

.do_sub:
    %bw    = cmp_lt_u.i64 %rlo2, %ublo
    %bw64  = zext.i64 %bw
    %rlo3  = sub.i64 %rlo2, %ublo [wrap]
    %rhi3a = sub.i64 %rhi2, %ubhi [wrap]
    %rhi3  = sub.i64 %rhi3a, %bw64 [wrap]
    %one   = const.i64 1
    %mhi   = shl.i64 %one, %bm64 [mask]
    %mlo   = shl.i64 %one, %b64 [mask]
    %qhi2  = or.i64 %qhi, %mhi
    %qlo2  = or.i64 %qlo, %mlo
    %qhi_n = select.i64 %ge64, %qhi2, %qhi
    %qlo_n = select.i64 %ge64, %qlo, %qlo2
    jmp .step(%qlo_n, %qhi_n, %rlo3, %rhi3)

.step(%qlo_s: i64, %qhi_s: i64, %rlo_s: i64, %rhi_s: i64):
    %nb_i = sub.i16 %bit, 1 [wrap]
    jmp .loop(%nb_i, %qlo_s, %qhi_s, %rlo_s, %rhi_s)

.finish(%fqlo: i64, %fqhi: i64, %frlo: i64, %frhi: i64):
    %wr_b    = cmp_ne.i16 %want_r, 0
    %res_lo0 = select.i64 %wr_b, %frlo, %fqlo
    %res_hi0 = select.i64 %wr_b, %frhi, %fqhi
    %qneg    = xor.i8 %na, %nb
    %rneg    = select.i8 %wr_b, %na, %qneg

    %nlo   = sub.i64 %z0, %res_lo0 [wrap]
    %ncy   = cmp_ne.i64 %res_lo0, 0
    %ncy64 = zext.i64 %ncy
    %nhi0  = sub.i64 %z0, %res_hi0 [wrap]
    %nhi   = sub.i64 %nhi0, %ncy64 [wrap]
    %res_lo = select.i64 %rneg, %nlo, %res_lo0
    %res_hi = select.i64 %rneg, %nhi, %res_hi0

    store.i64 %res_lo, %out, align 2
    %out_hi = ptr_add.i16 %out, 8
    store.i64 %res_hi, %out_hi, align 2
    ret
}

export func @__pir_divti3(%out: ptr, %alo: i64, %ahi: i64, %blo: i64, %bhi: i64) -> void cc "c" nounwind {
.entry:
    call @_u128_divmod(%out, %alo, %ahi, %blo, %bhi, 1, 0)
    ret
}

export func @__pir_udivti3(%out: ptr, %alo: i64, %ahi: i64, %blo: i64, %bhi: i64) -> void cc "c" nounwind {
.entry:
    call @_u128_divmod(%out, %alo, %ahi, %blo, %bhi, 0, 0)
    ret
}

export func @__pir_modti3(%out: ptr, %alo: i64, %ahi: i64, %blo: i64, %bhi: i64) -> void cc "c" nounwind {
.entry:
    call @_u128_divmod(%out, %alo, %ahi, %blo, %bhi, 1, 1)
    ret
}

export func @__pir_umodti3(%out: ptr, %alo: i64, %ahi: i64, %blo: i64, %bhi: i64) -> void cc "c" nounwind {
.entry:
    call @_u128_divmod(%out, %alo, %ahi, %blo, %bhi, 0, 1)
    ret
}

// =========================================================================
// 32-bit and 64-bit Software Atomics (single-core bare-metal)
// =========================================================================

export func @__pir_atomic_load_4(%p: ptr, %out: ptr) -> void cc "c" nounwind {
.entry:
    %v = load.i32 %p, align 2
    store.i32 %v, %out, align 2
    ret
}

export func @__pir_atomic_store_4(%p: ptr, %lo: i16, %hi: i16) -> void cc "c" nounwind {
.entry:
    store.i16 %lo, %p, align 2
    %p2 = ptr_add.i16 %p, 2
    store.i16 %hi, %p2, align 2
    ret
}

export func @__pir_atomic_rmw_4(%p: ptr, %out: ptr, %op: i16, %lo: i16, %hi: i16) -> void cc "c" nounwind {
.entry:
    %old  = load.i32 %p, align 2
    %lo32 = zext.i32 %lo
    %hi32 = zext.i32 %hi
    %hi_s = shl.i32 %hi32, 16 [mask]
    %rhs  = or.i32 %hi_s, %lo32
    switch.i16 %op, default .do_xchg [
        0 -> .do_add,
        1 -> .do_sub,
        2 -> .do_and,
        3 -> .do_or,
        4 -> .do_xor,
        5 -> .do_xchg
    ]
.do_add:
    %v0 = add.i32 %old, %rhs [wrap]
    jmp .done(%v0)
.do_sub:
    %v1 = sub.i32 %old, %rhs [wrap]
    jmp .done(%v1)
.do_and:
    %v2 = and.i32 %old, %rhs
    jmp .done(%v2)
.do_or:
    %v3 = or.i32 %old, %rhs
    jmp .done(%v3)
.do_xor:
    %v4 = xor.i32 %old, %rhs
    jmp .done(%v4)
.do_xchg:
    jmp .done(%rhs)
.done(%nv: i32):
    store.i32 %old, %out, align 2
    store.i32 %nv, %p, align 2
    ret
}

export func @__pir_atomic_cmpxchg_4(%p: ptr, %out: ptr, %elo: i16, %ehi: i16, %nlo: i16, %nhi: i16) -> i8 cc "c" nounwind {
.entry:
    %old  = load.i32 %p, align 2
    store.i32 %old, %out, align 2
    %el32 = zext.i32 %elo
    %eh32 = zext.i32 %ehi
    %eh_s = shl.i32 %eh32, 16 [mask]
    %exp  = or.i32 %eh_s, %el32
    %eq   = cmp_eq.i32 %old, %exp
    br %eq, .ok, .fail
.ok:
    %nl32 = zext.i32 %nlo
    %nh32 = zext.i32 %nhi
    %nh_s = shl.i32 %nh32, 16 [mask]
    %nv   = or.i32 %nh_s, %nl32
    store.i32 %nv, %p, align 2
    ret 1
.fail:
    ret 0
}

export func @__pir_atomic_load_8(%p: ptr, %out: ptr) -> void cc "c" nounwind {
.entry:
    %v = load.i64 %p, align 2
    store.i64 %v, %out, align 2
    ret
}

export func @__pir_atomic_store_8(%p: ptr, %lo: i32, %hi: i32) -> void cc "c" nounwind {
.entry:
    store.i32 %lo, %p, align 2
    %p4 = ptr_add.i16 %p, 4
    store.i32 %hi, %p4, align 2
    ret
}

export func @__pir_atomic_rmw_8(%p: ptr, %out: ptr, %op: i32, %lo: i32, %hi: i32) -> void cc "c" nounwind {
.entry:
    %old  = load.i64 %p, align 2
    %lo64 = zext.i64 %lo
    %hi64 = zext.i64 %hi
    %hi_s = shl.i64 %hi64, 32 [mask]
    %rhs  = or.i64 %hi_s, %lo64
    %op16 = trunc.i16 %op
    switch.i16 %op16, default .do_xchg [
        0 -> .do_add,
        1 -> .do_sub,
        2 -> .do_and,
        3 -> .do_or,
        4 -> .do_xor,
        5 -> .do_xchg
    ]
.do_add:
    %v0 = add.i64 %old, %rhs [wrap]
    jmp .done(%v0)
.do_sub:
    %v1 = sub.i64 %old, %rhs [wrap]
    jmp .done(%v1)
.do_and:
    %v2 = and.i64 %old, %rhs
    jmp .done(%v2)
.do_or:
    %v3 = or.i64 %old, %rhs
    jmp .done(%v3)
.do_xor:
    %v4 = xor.i64 %old, %rhs
    jmp .done(%v4)
.do_xchg:
    jmp .done(%rhs)
.done(%nv: i64):
    store.i64 %old, %out, align 2
    store.i64 %nv, %p, align 2
    ret
}

export func @__pir_atomic_cmpxchg_8(%p: ptr, %out: ptr, %elo: i32, %ehi: i32, %nlo: i32, %nhi: i32) -> i8 cc "c" nounwind {
.entry:
    %old  = load.i64 %p, align 2
    store.i64 %old, %out, align 2
    %el64 = zext.i64 %elo
    %eh64 = zext.i64 %ehi
    %eh_s = shl.i64 %eh64, 32 [mask]
    %exp  = or.i64 %eh_s, %el64
    %eq   = cmp_eq.i64 %old, %exp
    br %eq, .ok, .fail
.ok:
    %nl64 = zext.i64 %nlo
    %nh64 = zext.i64 %nhi
    %nh_s = shl.i64 %nh64, 32 [mask]
    %nv   = or.i64 %nh_s, %nl64
    store.i64 %nv, %p, align 2
    ret 1
.fail:
    ret 0
}

export func @__pir_atomic_load_16(%p: ptr, %out: ptr, %ord: i32) -> void cc "c" nounwind {
.entry:
    %lo = load.i64 %p, align 2
    %p8 = ptr_add.i16 %p, 8
    %hi = load.i64 %p8, align 2
    store.i64 %lo, %out, align 2
    %o8 = ptr_add.i16 %out, 8
    store.i64 %hi, %o8, align 2
    ret
}

export func @__pir_atomic_store_16(%p: ptr, %val: ptr, %ord: i32) -> void cc "c" nounwind {
.entry:
    %lo = load.i64 %val, align 2
    %v8 = ptr_add.i16 %val, 8
    %hi = load.i64 %v8, align 2
    store.i64 %lo, %p, align 2
    %p8 = ptr_add.i16 %p, 8
    store.i64 %hi, %p8, align 2
    ret
}

export func @__pir_atomic_rmw_16(%op: i32, %p: ptr, %val: ptr, %out: ptr, %ord: i32) -> void cc "c" nounwind {
.entry:
    %olo = load.i64 %p, align 2
    %p8  = ptr_add.i16 %p, 8
    %ohi = load.i64 %p8, align 2
    %vlo = load.i64 %val, align 2
    %v8  = ptr_add.i16 %val, 8
    %vhi = load.i64 %v8, align 2
    store.i64 %olo, %out, align 2
    %o8  = ptr_add.i16 %out, 8
    store.i64 %ohi, %o8, align 2
    %op16 = trunc.i16 %op
    switch.i16 %op16, default .done(%olo, %ohi) [
        0 -> .do_add,
        1 -> .do_sub,
        2 -> .do_and,
        3 -> .do_or,
        4 -> .do_xor,
        5 -> .do_xchg
    ]
.do_add:
    %alo  = add.i64 %olo, %vlo [wrap]
    %acy  = cmp_lt_u.i64 %alo, %olo
    %ac64 = zext.i64 %acy
    %ahi0 = add.i64 %ohi, %vhi [wrap]
    %ahi  = add.i64 %ahi0, %ac64 [wrap]
    jmp .done(%alo, %ahi)
.do_sub:
    %slo  = sub.i64 %olo, %vlo [wrap]
    %sbw  = cmp_lt_u.i64 %olo, %vlo
    %sb64 = zext.i64 %sbw
    %shi0 = sub.i64 %ohi, %vhi [wrap]
    %shi  = sub.i64 %shi0, %sb64 [wrap]
    jmp .done(%slo, %shi)
.do_and:
    %nlo0 = and.i64 %olo, %vlo
    %nhi0 = and.i64 %ohi, %vhi
    jmp .done(%nlo0, %nhi0)
.do_or:
    %nlo1 = or.i64 %olo, %vlo
    %nhi1 = or.i64 %ohi, %vhi
    jmp .done(%nlo1, %nhi1)
.do_xor:
    %nlo2 = xor.i64 %olo, %vlo
    %nhi2 = xor.i64 %ohi, %vhi
    jmp .done(%nlo2, %nhi2)
.do_xchg:
    jmp .done(%vlo, %vhi)
.done(%rlo: i64, %rhi: i64):
    store.i64 %rlo, %p, align 2
    store.i64 %rhi, %p8, align 2
    ret
}

export func @__pir_atomic_cmpxchg_16(%p: ptr, %exp: ptr, %des: ptr, %out: ptr, %so: i32, %fo: i32) -> i8 cc "c" nounwind {
.entry:
    %olo = load.i64 %p, align 2
    %p8  = ptr_add.i16 %p, 8
    %ohi = load.i64 %p8, align 2
    store.i64 %olo, %out, align 2
    %o8  = ptr_add.i16 %out, 8
    store.i64 %ohi, %o8, align 2
    %elo = load.i64 %exp, align 2
    %e8  = ptr_add.i16 %exp, 8
    %ehi = load.i64 %e8, align 2
    %eq0 = cmp_eq.i64 %olo, %elo
    %eq1 = cmp_eq.i64 %ohi, %ehi
    %eq  = and.i8 %eq0, %eq1
    br %eq, .ok, .fail
.ok:
    %dlo = load.i64 %des, align 2
    %d8  = ptr_add.i16 %des, 8
    %dhi = load.i64 %d8, align 2
    store.i64 %dlo, %p, align 2
    store.i64 %dhi, %p8, align 2
    ret 1
.fail:
    ret 0
}

// =========================================================================
// Structured Exception Unwinding
// =========================================================================

export func @__pir_unwind_resume(%exn: ptr) -> void cc "c" noreturn {
.entry:
    %hp    = addr @__pir_exc_head
    %frame = load.ptr %hp, align 2
    %fi    = ptrtoint.i16 %frame
    %z     = cmp_eq.i16 %fi, 0
    br %z, .no_frame, .unwind

.no_frame:
    call @__pir_i8051_exit(134)
    trap

.unwind:
    %prev = load.ptr %frame, align 2
    store.ptr %prev, %hp, align 2
    %ep   = ptr_add.i16 %frame, 2
    store.ptr %exn, %ep, align 2
    %jb   = ptr_add.i16 %frame, 4
    call @__pir_longjmp(%jb, 1)
    trap
}

// =========================================================================
// Freestanding Memory, Heap & I/O Shims
// =========================================================================

export func @memcpy(%dst: ptr, %src: ptr, %n: i16) -> ptr cc "c" nounwind {
.entry:
    jmp .loop(0)
.loop(%i: i16):
    %done = cmp_ge_u.i16 %i, %n
    br %done, .exit, .body
.body:
    %sp = ptr_add.i16 %src, %i
    %dp = ptr_add.i16 %dst, %i
    %v  = load.i8 %sp, align 1
    store.i8 %v, %dp, align 1
    %ni = add.i16 %i, 1 [wrap]
    jmp .loop(%ni)
.exit:
    ret %dst
}

export func @memmove(%dst: ptr, %src: ptr, %n: i16) -> ptr cc "c" nounwind {
.entry:
    %di  = ptrtoint.i16 %dst
    %si  = ptrtoint.i16 %src
    %fwd = cmp_le_u.i16 %di, %si
    br %fwd, .floop(0), .bloop(%n)
.floop(%i: i16):
    %fd = cmp_ge_u.i16 %i, %n
    br %fd, .exit, .fbody
.fbody:
    %sp = ptr_add.i16 %src, %i
    %dp = ptr_add.i16 %dst, %i
    %v  = load.i8 %sp, align 1
    store.i8 %v, %dp, align 1
    %ni = add.i16 %i, 1 [wrap]
    jmp .floop(%ni)
.bloop(%k: i16):
    %bd = cmp_eq.i16 %k, 0
    br %bd, .exit, .bbody
.bbody:
    %k1  = sub.i16 %k, 1 [wrap]
    %sp2 = ptr_add.i16 %src, %k1
    %dp2 = ptr_add.i16 %dst, %k1
    %v2  = load.i8 %sp2, align 1
    store.i8 %v2, %dp2, align 1
    jmp .bloop(%k1)
.exit:
    ret %dst
}

export func @memset(%dst: ptr, %c: i32, %n: i16) -> ptr cc "c" nounwind {
.entry:
    %b = trunc.i8 %c
    jmp .loop(0)
.loop(%i: i16):
    %done = cmp_ge_u.i16 %i, %n
    br %done, .exit, .body
.body:
    %dp = ptr_add.i16 %dst, %i
    store.i8 %b, %dp, align 1
    %ni = add.i16 %i, 1 [wrap]
    jmp .loop(%ni)
.exit:
    ret %dst
}

export func @memcmp(%a: ptr, %b: ptr, %n: i16) -> i32 cc "c" nounwind {
.entry:
    jmp .loop(0)
.loop(%i: i16):
    %done = cmp_ge_u.i16 %i, %n
    br %done, .eq, .body
.body:
    %ap = ptr_add.i16 %a, %i
    %bp = ptr_add.i16 %b, %i
    %av = load.i8 %ap, align 1
    %bv = load.i8 %bp, align 1
    %ne = cmp_ne.i8 %av, %bv
    br %ne, .diff, .next
.diff:
    %a32 = zext.i32 %av
    %b32 = zext.i32 %bv
    %d   = sub.i32 %a32, %b32 [wrap]
    ret %d
.next:
    %ni = add.i16 %i, 1 [wrap]
    jmp .loop(%ni)
.eq:
    ret 0
}

export func @strlen(%s: ptr) -> i16 cc "c" nounwind {
.entry:
    jmp .loop(0)
.loop(%i: i16):
    %p = ptr_add.i16 %s, %i
    %c = load.i8 %p, align 1
    %z = cmp_eq.i8 %c, 0
    br %z, .done, .next
.next:
    %ni = add.i16 %i, 1 [wrap]
    jmp .loop(%ni)
.done:
    ret %i
}

export func @malloc(%sz: i16) -> ptr cc "c" nounwind {
.entry:
    %z   = cmp_eq.i16 %sz, 0
    %sz1 = select.i16 %z, 1, %sz
    %a1  = add.i16 %sz1, 1 [wrap]
    %aln = and.i16 %a1, -2
    %cp  = addr @_heap_cur
    %cur = load.i16 %cp, align 2
    %hdr = add.i16 %cur, 2 [wrap]
    %end = add.i16 %hdr, %aln [wrap]
    %oom = cmp_gt_u.i16 %end, 4096
    br %oom, .null_ret, .ok
.null_ret:
    %np = inttoptr.ptr 0
    ret %np
.ok:
    %hb = addr @__heap_buf
    %hp = ptr_add.i16 %hb, %cur
    store.i16 %aln, %hp, align 2
    store.i16 %end, %cp, align 2
    %rp = ptr_add.i16 %hb, %hdr
    ret %rp
}

export func @calloc(%n: i16, %sz: i16) -> ptr cc "c" nounwind {
.entry:
    %tot = mul.i16 %n, %sz [wrap]
    %p   = call @malloc(%tot)
    %pi  = ptrtoint.i16 %p
    %is0 = cmp_eq.i16 %pi, 0
    br %is0, .done, .zero
.zero:
    call @memset(%p, 0, %tot)
    jmp .done
.done:
    ret %p
}

export func @realloc(%p: ptr, %sz: i16) -> ptr cc "c" nounwind {
.entry:
    %pi  = ptrtoint.i16 %p
    %is0 = cmp_eq.i16 %pi, 0
    br %is0, .do_malloc, .check_sz
.do_malloc:
    %m = call @malloc(%sz)
    ret %m
.check_sz:
    %sz0 = cmp_eq.i16 %sz, 0
    br %sz0, .ret_null, .grow
.ret_null:
    %np = inttoptr.ptr 0
    ret %np
.grow:
    %hp    = ptr_add.i16 %p, -2
    %oldsz = load.i16 %hp, align 2
    %np2   = call @malloc(%sz)
    %np2i  = ptrtoint.i16 %np2
    %fail  = cmp_eq.i16 %np2i, 0
    br %fail, .ret_null, .copy
.copy:
    %lt  = cmp_lt_u.i16 %oldsz, %sz
    %cpn = select.i16 %lt, %oldsz, %sz
    call @memcpy(%np2, %p, %cpn)
    ret %np2
}

export func @free(%p: ptr) -> void cc "c" nounwind {
.entry:
    ret
}

export func @putchar(%c: i32) -> i32 cc "c" nounwind {
.entry:
    %b   = and.i32 %c, 255
    %b16 = trunc.i16 %b
    call @__pir_i8051_putc(%b16)
    ret %b
}

export func @puts(%s: ptr) -> i32 cc "c" nounwind {
.entry:
    jmp .loop(0)
.loop(%i: i16):
    %p = ptr_add.i16 %s, %i
    %c = load.i8 %p, align 1
    %z = cmp_eq.i8 %c, 0
    br %z, .nl, .emit
.emit:
    %c16 = zext.i16 %c
    call @__pir_i8051_putc(%c16)
    %ni = add.i16 %i, 1 [wrap]
    jmp .loop(%ni)
.nl:
    call @__pir_i8051_putc(10)
    %tot16 = add.i16 %i, 1 [wrap]
    %tot32 = zext.i32 %tot16
    ret %tot32
}

func @_print_str(%s: ptr) -> i16 nounwind {
.entry:
    jmp .loop(0)
.loop(%i: i16):
    %p = ptr_add.i16 %s, %i
    %c = load.i8 %p, align 1
    %z = cmp_eq.i8 %c, 0
    br %z, .done, .emit
.emit:
    %c16 = zext.i16 %c
    call @__pir_i8051_putc(%c16)
    %ni = add.i16 %i, 1 [wrap]
    jmp .loop(%ni)
.done:
    ret %i
}

func @_print_uint(%v: i64, %base: i64, %upper: i16, %minw: i16, %zpad: i16) -> i16 nounwind {
.entry:
    %buf   = alloca [32 x i8], align 2
    %qp    = alloca i64, align 2
    %rp    = alloca i64, align 2
    %is_hi = cmp_ne.i16 %upper, 0
    %hi_p  = addr @_hex_hi
    %lo_p  = addr @_hex_lo
    %digs  = select.ptr %is_hi, %hi_p, %lo_p
    %z = cmp_eq.i64 %v, 0
    br %z, .zero_d, .dloop(%v, 0)
.zero_d:
    store.i8 48, %buf, align 1
    jmp .pad_chk(1)
.dloop(%cur: i64, %n: i16):
    %done = cmp_eq.i64 %cur, 0
    br %done, .pad_chk(%n), .dbody
.dbody:
    call @_u64_divmod(%cur, %base, %qp, %rp)
    %q  = load.i64 %qp, align 2
    %r  = load.i64 %rp, align 2
    %ri = trunc.i16 %r
    %dp = ptr_add.i16 %digs, %ri
    %ch = load.i8 %dp, align 1
    %bp = ptr_add.i16 %buf, %n
    store.i8 %ch, %bp, align 1
    %nn = add.i16 %n, 1 [wrap]
    jmp .dloop(%q, %nn)
.pad_chk(%ndig: i16):
    %need = sub.i16 %minw, %ndig [wrap]
    %zp   = cmp_ne.i16 %zpad, 0
    %pch  = select.i16 %zp, 48, 32
    jmp .pad_lp(%need, 0)
.pad_lp(%rem: i16, %pemit: i16):
    %gt0 = cmp_gt_s.i16 %rem, 0
    br %gt0, .pad_b, .ploop(%ndig, %pemit)
.pad_b:
    call @__pir_i8051_putc(%pch)
    %r1 = sub.i16 %rem, 1 [wrap]
    %pe1 = add.i16 %pemit, 1 [wrap]
    jmp .pad_lp(%r1, %pe1)
.ploop(%k: i16, %pout: i16):
    %pdone = cmp_eq.i16 %k, 0
    br %pdone, .ret_n, .pbody
.pbody:
    %k1   = sub.i16 %k, 1 [wrap]
    %bp2  = ptr_add.i16 %buf, %k1
    %ch2  = load.i8 %bp2, align 1
    %ch16 = zext.i16 %ch2
    call @__pir_i8051_putc(%ch16)
    jmp .ploop(%k1, %pout)
.ret_n:
    %tot = add.i16 %ndig, %pout [wrap]
    ret %tot
}

func @_print_double(%v0: f64, %prec0: i16) -> i16 nounwind {
.entry:
    // Pure-integer IEEE-754 f64 decoder (zero soft-float dependencies -> keeps printf tiny!).
    %bits  = bitcast.i64 %v0
    %sgn64 = shr.i64 %bits, 63 [mask]
    %sgn   = trunc.i16 %sgn64
    %exp64 = shr.i64 %bits, 52 [mask]
    %expm  = and.i64 %exp64, 2047
    %exp   = trunc.i16 %expm
    %fmask = const.i64 4503599627370495
    %frac  = and.i64 %bits, %fmask
    %is_sp = cmp_eq.i16 %exp, 2047
    br %is_sp, .special, .chk_sign
.special:
    %fnz = cmp_ne.i64 %frac, 0
    br %fnz, .p_nan, .sp_inf
.p_nan:
    %sn = addr @_str_nan
    %nn = call @_print_str(%sn)
    ret %nn
.sp_inf:
    %sneg = cmp_ne.i16 %sgn, 0
    br %sneg, .sp_neg_inf, .p_inf(0)
.sp_neg_inf:
    call @__pir_i8051_putc(45)
    jmp .p_inf(1)
.chk_sign:
    %is_neg = cmp_ne.i16 %sgn, 0
    br %is_neg, .do_neg, .do_num(0)
.do_neg:
    call @__pir_i8051_putc(45)
    jmp .do_num(1)
.p_inf(%n_inf: i16):
    %si = addr @_str_inf
    %ni = call @_print_str(%si)
    %ti = add.i16 %n_inf, %ni [wrap]
    ret %ti
.do_num(%n0: i16):
    %p_neg = cmp_lt_s.i16 %prec0, 0
    %p1    = select.i16 %p_neg, 6, %prec0
    %p_hi  = cmp_gt_s.i16 %p1, 9
    %prec  = select.i16 %p_hi, 9, %p1
    jmp .sloop(0, 1)
.sloop(%si2: i16, %sc: i32):
    %sdone = cmp_ge_s.i16 %si2, %prec
    br %sdone, .decode(%sc), .sbody
.sbody:
    %sc2 = mul.i32 %sc, 10 [wrap]
    %si3 = add.i16 %si2, 1 [wrap]
    jmp .sloop(%si3, %sc2)
.decode(%iscale: i32):
    %is_z = cmp_eq.i16 %exp, 0
    br %is_z, .fmt(%iscale, 0, 0), .non_zero
.non_zero:
    %e     = sub.i16 %exp, 1023 [wrap]
    %ge32  = cmp_ge_s.i16 %e, 32
    br %ge32, .p_inf(%n0), .has_e
.has_e:
    %imp   = const.i64 4503599627370496
    %mant  = or.i64 %frac, %imp
    %eneg  = cmp_lt_s.i16 %e, 0
    br %eneg, .e_neg, .e_pos
.e_pos:
    %sh_i  = sub.i16 52, %e [wrap]
    %shi64 = zext.i64 %sh_i
    %ip64p = shr.i64 %mant, %shi64 [mask]
    %ipp   = trunc.i32 %ip64p
    %e64   = zext.i64 %e
    %msh   = shl.i64 %mant, %e64 [mask]
    %mf    = and.i64 %msh, %fmask
    %fb64p = shr.i64 %mf, 20 [mask]
    %fbp   = trunc.i32 %fb64p
    jmp .fmt(%iscale, %ipp, %fbp)
.e_neg:
    %sh_n  = sub.i16 0, %e [wrap]
    %too_s = cmp_gt_s.i16 %sh_n, 33
    br %too_s, .fmt(%iscale, 0, 0), .e_neg_ok
.e_neg_ok:
    %sh_t  = add.i16 %sh_n, 20 [wrap]
    %sht64 = zext.i64 %sh_t
    %fb64n = shr.i64 %mant, %sht64 [mask]
    %fbn   = trunc.i32 %fb64n
    jmp .fmt(%iscale, 0, %fbn)
.fmt(%isc: i32, %ipart0: i32, %fbin: i32):
    %fb64     = zext.i64 %fbin
    %sc64     = zext.i64 %isc
    %prod     = mul.i64 %fb64, %sc64 [wrap]
    %half     = const.i64 2147483648
    %prod_r   = add.i64 %prod, %half [wrap]
    %fp64     = shr.i64 %prod_r, 32 [mask]
    %fpart0   = trunc.i32 %fp64
    %ovf      = cmp_ge_u.i32 %fpart0, %isc
    %fpart_ov = sub.i32 %fpart0, %isc [wrap]
    %ipart_ov = add.i32 %ipart0, 1 [wrap]
    %fpart    = select.i32 %ovf, %fpart_ov, %fpart0
    %ipart    = select.i32 %ovf, %ipart_ov, %ipart0

    %ip64  = zext.i64 %ipart
    %n1    = call @_print_uint(%ip64, 10, 0, 0, 0)
    %tot1  = add.i16 %n0, %n1 [wrap]
    %has_p = cmp_gt_s.i16 %prec, 0
    br %has_p, .do_frac, .done(%tot1)
.do_frac:
    call @__pir_i8051_putc(46)
    %tot2 = add.i16 %tot1, 1 [wrap]
    %fbuf = alloca [16 x i8], align 2
    %pm1  = sub.i16 %prec, 1 [wrap]
    jmp .floop(%pm1, %fpart)
.floop(%fi: i16, %fpv: i32):
    %fdone = cmp_lt_s.i16 %fi, 0
    br %fdone, .fprint(0), .fbody
.fbody:
    %dig = rem_u.i32 %fpv, 10
    %fpn = div_u.i32 %fpv, 10
    %ch  = add.i32 %dig, 48 [wrap]
    %ch8 = trunc.i8 %ch
    %bp  = ptr_add.i16 %fbuf, %fi
    store.i8 %ch8, %bp, align 1
    %fi2 = sub.i16 %fi, 1 [wrap]
    jmp .floop(%fi2, %fpn)
.fprint(%pi: i16):
    %pdone = cmp_ge_s.i16 %pi, %prec
    br %pdone, .frac_end, .fpbody
.fpbody:
    %bp2 = ptr_add.i16 %fbuf, %pi
    %c8  = load.i8 %bp2, align 1
    %c16 = zext.i16 %c8
    call @__pir_i8051_putc(%c16)
    %pi2 = add.i16 %pi, 1 [wrap]
    jmp .fprint(%pi2)
.frac_end:
    %tot3 = add.i16 %tot2, %prec [wrap]
    jmp .done(%tot3)
.done(%res: i16):
    ret %res
}

export func @printf(%fmt: ptr, ...) -> i32 cc "c" nounwind {
.entry:
    %ap = alloca va_list
    va_start %ap
    jmp .loop(%fmt, 0)

.loop(%s: ptr, %tot: i16):
    %c = load.i8 %s, align 1
    %z = cmp_eq.i8 %c, 0
    br %z, .finish(%tot), .check_pct

.check_pct:
    %is_pct = cmp_eq.i8 %c, 37
    br %is_pct, .spec_start, .plain

.plain:
    %c16 = zext.i16 %c
    call @__pir_i8051_putc(%c16)
    %s1 = ptr_add.i16 %s, 1
    %t1 = add.i16 %tot, 1 [wrap]
    jmp .loop(%s1, %t1)

.spec_start:
    %s2    = ptr_add.i16 %s, 1
    %c2    = load.i8 %s2, align 1
    %is_p2 = cmp_eq.i8 %c2, 37
    br %is_p2, .emit_pct, .skip_flags(%s2, 0)

.emit_pct:
    call @__pir_i8051_putc(37)
    %s3 = ptr_add.i16 %s2, 1
    %t2 = add.i16 %tot, 1 [wrap]
    jmp .loop(%s3, %t2)

.skip_flags(%sf: ptr, %zp0: i16):
    %cf    = load.i8 %sf, align 1
    %f1    = cmp_eq.i8 %cf, 45
    %f2    = cmp_eq.i8 %cf, 43
    %f3    = cmp_eq.i8 %cf, 32
    %f4    = cmp_eq.i8 %cf, 48
    %f5    = cmp_eq.i8 %cf, 35
    %fa    = or.i8 %f1, %f2
    %fb    = or.i8 %f3, %f4
    %fc    = or.i8 %fa, %fb
    %is_fl = or.i8 %fc, %f5
    br %is_fl, .sf_next, .skip_width(%sf, %zp0, 0)
.sf_next:
    %zp1 = select.i16 %f4, 1, %zp0
    %sf2 = ptr_add.i16 %sf, 1
    jmp .skip_flags(%sf2, %zp1)

.skip_width(%sw: ptr, %zpw: i16, %wid: i16):
    %cw  = load.i8 %sw, align 1
    %ge0 = cmp_ge_u.i8 %cw, 48
    %le9 = cmp_le_u.i8 %cw, 57
    %isd = and.i8 %ge0, %le9
    br %isd, .sw_next, .check_dot(%sw, %zpw, %wid)
.sw_next:
    %w10 = mul.i16 %wid, 10 [wrap]
    %cw16 = zext.i16 %cw
    %wd  = sub.i16 %cw16, 48 [wrap]
    %wn  = add.i16 %w10, %wd [wrap]
    %sw2 = ptr_add.i16 %sw, 1
    jmp .skip_width(%sw2, %zpw, %wn)

.check_dot(%sd: ptr, %zpd: i16, %widd: i16):
    %cd     = load.i8 %sd, align 1
    %is_dot = cmp_eq.i8 %cd, 46
    br %is_dot, .dot_start, .check_len(%sd, %zpd, %widd, -1)
.dot_start:
    %sd1 = ptr_add.i16 %sd, 1
    jmp .prec_loop(%sd1, 0)
.prec_loop(%sp: ptr, %pr: i16):
    %cp   = load.i8 %sp, align 1
    %pge  = cmp_ge_u.i8 %cp, 48
    %ple  = cmp_le_u.i8 %cp, 57
    %pisd = and.i8 %pge, %ple
    br %pisd, .prec_step, .check_len(%sp, %zpd, %widd, %pr)
.prec_step:
    %pr10 = mul.i16 %pr, 10 [wrap]
    %cp16 = zext.i16 %cp
    %dv   = sub.i16 %cp16, 48 [wrap]
    %prn  = add.i16 %pr10, %dv [wrap]
    %sp2  = ptr_add.i16 %sp, 1
    jmp .prec_loop(%sp2, %prn)

.check_len(%sl: ptr, %zpl: i16, %widl: i16, %prec_l: i16):
    %cl   = load.i8 %sl, align 1
    %is_l = cmp_eq.i8 %cl, 108
    br %is_l, .len_l1, .dispatch(%sl, %zpl, %widl, %prec_l, 0)
.len_l1:
    %sl1    = ptr_add.i16 %sl, 1
    %cl1    = load.i8 %sl1, align 1
    %is_ll1 = cmp_eq.i8 %cl1, 108
    br %is_ll1, .len_l2, .dispatch(%sl1, %zpl, %widl, %prec_l, 0)
.len_l2:
    %sl2 = ptr_add.i16 %sl1, 1
    jmp .dispatch(%sl2, %zpl, %widl, %prec_l, 1)

.dispatch(%sc: ptr, %zp_d: i16, %wid_d: i16, %prec: i16, %is_ll: i16):
    %cc    = load.i8 %sc, align 1
    %snext = ptr_add.i16 %sc, 1
    %cc16  = zext.i16 %cc
    switch.i16 %cc16, default .loop(%snext, %tot) [
        100 -> .fmt_d,
        105 -> .fmt_d,
        117 -> .fmt_u,
        120 -> .fmt_x,
        88  -> .fmt_X,
        102 -> .fmt_f,
        70  -> .fmt_f,
        99  -> .fmt_c,
        115 -> .fmt_s
    ]

.fmt_d:
    %ll_b = cmp_ne.i16 %is_ll, 0
    br %ll_b, .d_64, .d_32
.d_64:
    %v64 = va_arg.i64 %ap
    jmp .d_emit(%v64)
.d_32:
    %v32  = va_arg.i32 %ap
    %vs64 = sext.i64 %v32
    jmp .d_emit(%vs64)
.d_emit(%dv2: i64):
    %neg = cmp_lt_s.i64 %dv2, 0
    br %neg, .d_neg, .d_pos
.d_neg:
    call @__pir_i8051_putc(45)
    %z64 = const.i64 0
    %ab  = sub.i64 %z64, %dv2 [wrap]
    %nd  = call @_print_uint(%ab, 10, 0, %wid_d, %zp_d)
    %nt1 = add.i16 %tot, 1 [wrap]
    %nt2 = add.i16 %nt1, %nd [wrap]
    jmp .loop(%snext, %nt2)
.d_pos:
    %np  = call @_print_uint(%dv2, 10, 0, %wid_d, %zp_d)
    %ntp = add.i16 %tot, %np [wrap]
    jmp .loop(%snext, %ntp)

.fmt_u:
    %ull_b = cmp_ne.i16 %is_ll, 0
    br %ull_b, .u_64, .u_32
.u_64:
    %uv64 = va_arg.i64 %ap
    jmp .u_emit(%uv64)
.u_32:
    %uv32 = va_arg.i32 %ap
    %uz64 = zext.i64 %uv32
    jmp .u_emit(%uz64)
.u_emit(%uv: i64):
    %nu  = call @_print_uint(%uv, 10, 0, %wid_d, %zp_d)
    %ntu = add.i16 %tot, %nu [wrap]
    jmp .loop(%snext, %ntu)

.fmt_x:
    %xll_b = cmp_ne.i16 %is_ll, 0
    br %xll_b, .x_64, .x_32
.x_64:
    %xv64 = va_arg.i64 %ap
    jmp .x_emit(%xv64, 0)
.x_32:
    %xv32 = va_arg.i32 %ap
    %xz64 = zext.i64 %xv32
    jmp .x_emit(%xz64, 0)
.fmt_X:
    %Xll_b = cmp_ne.i16 %is_ll, 0
    br %Xll_b, .X_64, .X_32
.X_64:
    %Xv64 = va_arg.i64 %ap
    jmp .x_emit(%Xv64, 1)
.X_32:
    %Xv32 = va_arg.i32 %ap
    %Xz64 = zext.i64 %Xv32
    jmp .x_emit(%Xz64, 1)
.x_emit(%xv: i64, %up: i16):
    %nx  = call @_print_uint(%xv, 16, %up, %wid_d, %zp_d)
    %ntx = add.i16 %tot, %nx [wrap]
    jmp .loop(%snext, %ntx)

.fmt_f:
    %fv  = va_arg.f64 %ap
    %nf  = call @_print_double(%fv, %prec)
    %ntf = add.i16 %tot, %nf [wrap]
    jmp .loop(%snext, %ntf)

.fmt_c:
    %cv  = va_arg.i32 %ap
    %cb  = and.i32 %cv, 255
    %cb16 = trunc.i16 %cb
    call @__pir_i8051_putc(%cb16)
    %ntc = add.i16 %tot, 1 [wrap]
    jmp .loop(%snext, %ntc)

.fmt_s:
    %sv  = va_arg.ptr %ap
    %svi = ptrtoint.i16 %sv
    %sn  = cmp_eq.i16 %svi, 0
    %np0 = addr @_str_null
    %str = select.ptr %sn, %np0, %sv
    %ns  = call @_print_str(%str)
    %nts = add.i16 %tot, %ns [wrap]
    jmp .loop(%snext, %nts)

.finish(%final: i16):
    va_end %ap
    %f32 = zext.i32 %final
    ret %f32
}

export func @exit(%code: i32) -> void cc "c" noreturn {
.entry:
    %c = and.i32 %code, 255
    %c16 = trunc.i16 %c
    call @__pir_i8051_exit(%c16)
    trap
}

export func @abort() -> void cc "c" noreturn {
.entry:
    call @__pir_i8051_exit(132)
    trap
}

// =========================================================================
// Freestanding IEEE-754 Math Helpers (trunc/floor/ceil/round/sqrt/fma)
// =========================================================================

export func @trunc(%x: f64) -> f64 cc "c" nounwind {
.entry:
    %u   = bitcast.i64 %x
    %es  = shr.i64 %u, 52 [mask]
    %em  = and.i64 %es, 2047
    %e16 = trunc.i16 %em
    %exp = sub.i16 %e16, 1023 [wrap]
    %lt0 = cmp_lt_s.i16 %exp, 0
    br %lt0, .ret_z, .chk_hi
.ret_z:
    %sm = const.i64 -9223372036854775808
    %z  = and.i64 %u, %sm
    %zf = bitcast.f64 %z
    ret %zf
.chk_hi:
    %ge52 = cmp_ge_s.i16 %exp, 52
    br %ge52, .ret_x, .mask_it
.ret_x:
    ret %x
.mask_it:
    %sh   = sub.i16 52, %exp [wrap]
    %sh64 = zext.i64 %sh
    %one  = const.i64 1
    %unit = shl.i64 %one, %sh64 [mask]
    %m    = sub.i64 %unit, 1 [wrap]
    %all1 = const.i64 -1
    %nm   = xor.i64 %m, %all1
    %r    = and.i64 %u, %nm
    %rf   = bitcast.f64 %r
    ret %rf
}

export func @floor(%x: f64) -> f64 cc "c" nounwind {
.entry:
    %u    = bitcast.i64 %x
    %es   = shr.i64 %u, 52 [mask]
    %em   = and.i64 %es, 2047
    %e16  = trunc.i16 %em
    %exp  = sub.i16 %e16, 1023 [wrap]
    %s64  = shr.i64 %u, 63 [mask]
    %neg  = cmp_ne.i64 %s64, 0
    %ge52 = cmp_ge_s.i16 %exp, 52
    br %ge52, .ret_x, .chk_lt0
.ret_x:
    ret %x
.chk_lt0:
    %lt0 = cmp_lt_s.i16 %exp, 0
    br %lt0, .small, .normal
.small:
    %abs_m = const.i64 9223372036854775807
    %au    = and.i64 %u, %abs_m
    %iz    = cmp_eq.i64 %au, 0
    br %iz, .ret_x, .sm_nz
.sm_nz:
    %m1  = const.i64 -4616189618054758400
    %z0  = const.i64 0
    %ru  = select.i64 %neg, %m1, %z0
    %rf  = bitcast.f64 %ru
    ret %rf
.normal:
    %sh   = sub.i16 52, %exp [wrap]
    %sh64 = zext.i64 %sh
    %one  = const.i64 1
    %unit = shl.i64 %one, %sh64 [mask]
    %m    = sub.i64 %unit, 1 [wrap]
    %fr   = and.i64 %u, %m
    %fz   = cmp_eq.i64 %fr, 0
    br %fz, .ret_x, .do_fl
.do_fl:
    %all1 = const.i64 -1
    %nm   = xor.i64 %m, %all1
    %t    = and.i64 %u, %nm
    %tu   = add.i64 %t, %unit [wrap]
    %ru2  = select.i64 %neg, %tu, %t
    %rf2  = bitcast.f64 %ru2
    ret %rf2
}

export func @ceil(%x: f64) -> f64 cc "c" nounwind {
.entry:
    %u    = bitcast.i64 %x
    %es   = shr.i64 %u, 52 [mask]
    %em   = and.i64 %es, 2047
    %e16  = trunc.i16 %em
    %exp  = sub.i16 %e16, 1023 [wrap]
    %s64  = shr.i64 %u, 63 [mask]
    %neg  = cmp_ne.i64 %s64, 0
    %ge52 = cmp_ge_s.i16 %exp, 52
    br %ge52, .ret_x, .chk_lt0
.ret_x:
    ret %x
.chk_lt0:
    %lt0 = cmp_lt_s.i16 %exp, 0
    br %lt0, .small, .normal
.small:
    %abs_m = const.i64 9223372036854775807
    %au    = and.i64 %u, %abs_m
    %iz    = cmp_eq.i64 %au, 0
    br %iz, .ret_x, .sm_nz
.sm_nz:
    %mz  = const.i64 -9223372036854775808
    %p1  = const.i64 4607182418800017408
    %ru  = select.i64 %neg, %mz, %p1
    %rf  = bitcast.f64 %ru
    ret %rf
.normal:
    %sh   = sub.i16 52, %exp [wrap]
    %sh64 = zext.i64 %sh
    %one  = const.i64 1
    %unit = shl.i64 %one, %sh64 [mask]
    %m    = sub.i64 %unit, 1 [wrap]
    %fr   = and.i64 %u, %m
    %fz   = cmp_eq.i64 %fr, 0
    br %fz, .ret_x, .do_cl
.do_cl:
    %all1 = const.i64 -1
    %nm   = xor.i64 %m, %all1
    %t    = and.i64 %u, %nm
    %tu   = add.i64 %t, %unit [wrap]
    %ru2  = select.i64 %neg, %t, %tu
    %rf2  = bitcast.f64 %ru2
    ret %rf2
}

export func @round(%x: f64) -> f64 cc "c" nounwind {
.entry:
    %u    = bitcast.i64 %x
    %es   = shr.i64 %u, 52 [mask]
    %em   = and.i64 %es, 2047
    %e16  = trunc.i16 %em
    %exp  = sub.i16 %e16, 1023 [wrap]
    %sm   = const.i64 -9223372036854775808
    %sbit = and.i64 %u, %sm
    %ge52 = cmp_ge_s.i16 %exp, 52
    br %ge52, .ret_x, .chk_m1
.ret_x:
    ret %x
.chk_m1:
    %ltm1 = cmp_lt_s.i16 %exp, -1
    br %ltm1, .ret_sz, .chk_eqm1
.ret_sz:
    %sf = bitcast.f64 %sbit
    ret %sf
.chk_eqm1:
    %eqm1 = cmp_eq.i16 %exp, -1
    br %eqm1, .ret_s1, .normal
.ret_s1:
    %p1  = const.i64 4607182418800017408
    %s1  = or.i64 %sbit, %p1
    %s1f = bitcast.f64 %s1
    ret %s1f
.normal:
    %sh   = sub.i16 52, %exp [wrap]
    %sh64 = zext.i64 %sh
    %one  = const.i64 1
    %unit = shl.i64 %one, %sh64 [mask]
    %half = shr.i64 %unit, 1 [mask]
    %m    = sub.i64 %unit, 1 [wrap]
    %all1 = const.i64 -1
    %nm   = xor.i64 %m, %all1
    %t    = and.i64 %u, %nm
    %fr   = and.i64 %u, %m
    %up   = cmp_ge_u.i64 %fr, %half
    %tu   = add.i64 %t, %unit [wrap]
    %ru   = select.i64 %up, %tu, %t
    %rf   = bitcast.f64 %ru
    ret %rf
}

export func @sqrt(%x: f64) -> f64 cc "c" nounwind {
.entry:
    %u     = bitcast.i64 %x
    %abs_m = const.i64 9223372036854775807
    %au    = and.i64 %u, %abs_m
    %iz    = cmp_eq.i64 %au, 0
    br %iz, .ret_x, .chk_neg
.ret_x:
    ret %x
.chk_neg:
    %s64 = shr.i64 %u, 63 [mask]
    %neg = cmp_ne.i64 %s64, 0
    br %neg, .ret_nan, .chk_sp
.ret_nan:
    %qnan  = const.i64 9221120237041090560
    %qnanf = bitcast.f64 %qnan
    ret %qnanf
.chk_sp:
    %es  = shr.i64 %u, 52 [mask]
    %em  = and.i64 %es, 2047
    %e16 = trunc.i16 %em
    %isp = cmp_eq.i16 %e16, 2047
    br %isp, .ret_x, .init
.init:
    %exp  = sub.i16 %e16, 1023 [wrap]
    %eh   = sar.i16 %exp, 1 [mask]
    %ge   = add.i16 %eh, 1023 [wrap]
    %ge64 = zext.i64 %ge
    %ges  = shl.i64 %ge64, 52 [mask]
    %fmk  = const.i64 4503599627370495
    %fm   = and.i64 %u, %fmk
    %fmh  = shr.i64 %fm, 1 [mask]
    %g0   = or.i64 %ges, %fmh
    %gz   = cmp_eq.i64 %g0, 0
    %onef = const.i64 4607182418800017408
    %g1   = select.i64 %gz, %onef, %g0
    %gf   = bitcast.f64 %g1
    jmp .loop(0, %gf)
.loop(%i: i16, %g: f64):
    %done = cmp_ge_s.i16 %i, 8
    br %done, .finish(%g), .step
.step:
    %q    = fdiv.f64 %x, %g
    %s    = fadd.f64 %g, %q
    %half = const.f64 0.5
    %gn   = fmul.f64 %half, %s
    %i1   = add.i16 %i, 1 [wrap]
    jmp .loop(%i1, %gn)
.finish(%res: f64):
    ret %res
}

export func @fma(%a: f64, %b: f64, %c: f64) -> f64 cc "c" nounwind {
.entry:
    %p = fmul.f64 %a, %b
    %r = fadd.f64 %p, %c
    ret %r
}

export func @truncf(%x: f32) -> f32 cc "c" nounwind {
.entry:
    %u   = bitcast.i32 %x
    %es  = shr.i32 %u, 23 [mask]
    %em  = and.i32 %es, 255
    %e16 = trunc.i16 %em
    %exp = sub.i16 %e16, 127 [wrap]
    %lt0 = cmp_lt_s.i16 %exp, 0
    br %lt0, .ret_z, .chk_hi
.ret_z:
    %sm = const.i32 -2147483648
    %z  = and.i32 %u, %sm
    %zf = bitcast.f32 %z
    ret %zf
.chk_hi:
    %ge23 = cmp_ge_s.i16 %exp, 23
    br %ge23, .ret_x, .mask_it
.ret_x:
    ret %x
.mask_it:
    %sh   = sub.i16 23, %exp [wrap]
    %sh32 = zext.i32 %sh
    %one  = const.i32 1
    %unit = shl.i32 %one, %sh32 [mask]
    %m    = sub.i32 %unit, 1 [wrap]
    %nm   = xor.i32 %m, -1
    %r    = and.i32 %u, %nm
    %rf   = bitcast.f32 %r
    ret %rf
}

export func @floorf(%x: f32) -> f32 cc "c" nounwind {
.entry:
    %u    = bitcast.i32 %x
    %es   = shr.i32 %u, 23 [mask]
    %em   = and.i32 %es, 255
    %e16  = trunc.i16 %em
    %exp  = sub.i16 %e16, 127 [wrap]
    %s32  = shr.i32 %u, 31 [mask]
    %neg  = cmp_ne.i32 %s32, 0
    %ge23 = cmp_ge_s.i16 %exp, 23
    br %ge23, .ret_x, .chk_lt0
.ret_x:
    ret %x
.chk_lt0:
    %lt0 = cmp_lt_s.i16 %exp, 0
    br %lt0, .small, .normal
.small:
    %au = and.i32 %u, 2147483647
    %iz = cmp_eq.i32 %au, 0
    br %iz, .ret_x, .sm_nz
.sm_nz:
    %m1 = const.i32 -1082130432
    %ru = select.i32 %neg, %m1, 0
    %rf = bitcast.f32 %ru
    ret %rf
.normal:
    %sh   = sub.i16 23, %exp [wrap]
    %sh32 = zext.i32 %sh
    %one  = const.i32 1
    %unit = shl.i32 %one, %sh32 [mask]
    %m    = sub.i32 %unit, 1 [wrap]
    %fr   = and.i32 %u, %m
    %fz   = cmp_eq.i32 %fr, 0
    br %fz, .ret_x, .do_fl
.do_fl:
    %nm  = xor.i32 %m, -1
    %t   = and.i32 %u, %nm
    %tu  = add.i32 %t, %unit [wrap]
    %ru2 = select.i32 %neg, %tu, %t
    %rf2 = bitcast.f32 %ru2
    ret %rf2
}

export func @ceilf(%x: f32) -> f32 cc "c" nounwind {
.entry:
    %u    = bitcast.i32 %x
    %es   = shr.i32 %u, 23 [mask]
    %em   = and.i32 %es, 255
    %e16  = trunc.i16 %em
    %exp  = sub.i16 %e16, 127 [wrap]
    %s32  = shr.i32 %u, 31 [mask]
    %neg  = cmp_ne.i32 %s32, 0
    %ge23 = cmp_ge_s.i16 %exp, 23
    br %ge23, .ret_x, .chk_lt0
.ret_x:
    ret %x
.chk_lt0:
    %lt0 = cmp_lt_s.i16 %exp, 0
    br %lt0, .small, .normal
.small:
    %au = and.i32 %u, 2147483647
    %iz = cmp_eq.i32 %au, 0
    br %iz, .ret_x, .sm_nz
.sm_nz:
    %mz = const.i32 -2147483648
    %p1 = const.i32 1065353216
    %ru = select.i32 %neg, %mz, %p1
    %rf = bitcast.f32 %ru
    ret %rf
.normal:
    %sh   = sub.i16 23, %exp [wrap]
    %sh32 = zext.i32 %sh
    %one  = const.i32 1
    %unit = shl.i32 %one, %sh32 [mask]
    %m    = sub.i32 %unit, 1 [wrap]
    %fr   = and.i32 %u, %m
    %fz   = cmp_eq.i32 %fr, 0
    br %fz, .ret_x, .do_cl
.do_cl:
    %nm  = xor.i32 %m, -1
    %t   = and.i32 %u, %nm
    %tu  = add.i32 %t, %unit [wrap]
    %ru2 = select.i32 %neg, %t, %tu
    %rf2 = bitcast.f32 %ru2
    ret %rf2
}

export func @roundf(%x: f32) -> f32 cc "c" nounwind {
.entry:
    %u    = bitcast.i32 %x
    %es   = shr.i32 %u, 23 [mask]
    %em   = and.i32 %es, 255
    %e16  = trunc.i16 %em
    %exp  = sub.i16 %e16, 127 [wrap]
    %sm   = const.i32 -2147483648
    %sbit = and.i32 %u, %sm
    %ge23 = cmp_ge_s.i16 %exp, 23
    br %ge23, .ret_x, .chk_m1
.ret_x:
    ret %x
.chk_m1:
    %ltm1 = cmp_lt_s.i16 %exp, -1
    br %ltm1, .ret_sz, .chk_eqm1
.ret_sz:
    %sf = bitcast.f32 %sbit
    ret %sf
.chk_eqm1:
    %eqm1 = cmp_eq.i16 %exp, -1
    br %eqm1, .ret_s1, .normal
.ret_s1:
    %p1  = const.i32 1065353216
    %s1  = or.i32 %sbit, %p1
    %s1f = bitcast.f32 %s1
    ret %s1f
.normal:
    %sh   = sub.i16 23, %exp [wrap]
    %sh32 = zext.i32 %sh
    %one  = const.i32 1
    %unit = shl.i32 %one, %sh32 [mask]
    %half = shr.i32 %unit, 1 [mask]
    %m    = sub.i32 %unit, 1 [wrap]
    %nm   = xor.i32 %m, -1
    %t    = and.i32 %u, %nm
    %fr   = and.i32 %u, %m
    %up   = cmp_ge_u.i32 %fr, %half
    %tu   = add.i32 %t, %unit [wrap]
    %ru   = select.i32 %up, %tu, %t
    %rf   = bitcast.f32 %ru
    ret %rf
}

export func @sqrtf(%x: f32) -> f32 cc "c" nounwind {
.entry:
    %xd = fpext.f64 %x
    %rd = call @sqrt(%xd)
    %r  = fptrunc.f32 %rd
    ret %r
}

export func @fmaf(%a: f32, %b: f32, %c: f32) -> f32 cc "c" nounwind {
.entry:
    %ad = fpext.f64 %a
    %bd = fpext.f64 %b
    %cd = fpext.f64 %c
    %p  = fmul.f64 %ad, %bd
    %s  = fadd.f64 %p, %cd
    %r  = fptrunc.f32 %s
    ret %r
}
