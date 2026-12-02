// Copyright (c) 2026 Ummon Karpe
// SPDX-License-Identifier: BSD-3-Clause
//
// Freestanding PIR runtime library for bare-metal Xtensa Call0 (xtensa-unknown-elf),
// compiled directly by pirc itself!

target "xtensa-unknown-elf"

extern func @_pir_xt_putc(%ch: i32) -> void cc "c" nounwind
extern func @_pir_xt_exit(%code: i32) -> void cc "c" noreturn
extern func @__pir_longjmp(%jb: ptr, %val: i32) -> void cc "c" noreturn

weak @__pir_exc_head = tls ptr = 0, align 4
@__heap_buf          = global [262144 x i8] = zeroinit, align 16
@_heap_cur           = global i32 = 0, align 4
@_hex_lo             = data align 1 { "0123456789abcdef", 0 }
@_hex_hi             = data align 1 { "0123456789ABCDEF", 0 }
@_str_nan            = data align 1 { "nan", 0 }
@_str_inf            = data align 1 { "inf", 0 }
@_str_null           = data align 1 { "(null)", 0 }

// =========================================================================
// 64-bit Unsigned Div/Mod (bit-by-bit restoring division)
// =========================================================================

func @_u64_divmod(%a: i64, %b: i64, %q_out: ptr, %r_out: ptr) -> void nounwind {
.entry:
    jmp .loop(63, 0, 0)

.loop(%bit: i32, %q: i64, %r: i64):
    %done = cmp_lt_s.i32 %bit, 0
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
    %nb = sub.i32 %bit, 1 [wrap]
    jmp .loop(%nb, %qn, %rn)

.finish:
    store.i64 %q, %q_out, align 4
    store.i64 %r, %r_out, align 4
    ret
}

export func @__udivdi3(%a: i64, %b: i64) -> i64 cc "c" nounwind {
.entry:
    %qp = alloca i64, align 4
    %rp = alloca i64, align 4
    call @_u64_divmod(%a, %b, %qp, %rp)
    %q  = load.i64 %qp, align 4
    ret %q
}

export func @__umoddi3(%a: i64, %b: i64) -> i64 cc "c" nounwind {
.entry:
    %qp = alloca i64, align 4
    %rp = alloca i64, align 4
    call @_u64_divmod(%a, %b, %qp, %rp)
    %r  = load.i64 %rp, align 4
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
    %qp  = alloca i64, align 4
    %rp  = alloca i64, align 4
    call @_u64_divmod(%ua, %ub, %qp, %rp)
    %q   = load.i64 %qp, align 4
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
    %qp  = alloca i64, align 4
    %rp  = alloca i64, align 4
    call @_u64_divmod(%ua, %ub, %qp, %rp)
    %r   = load.i64 %rp, align 4
    %nr  = sub.i64 %z0, %r [wrap]
    %res = select.i64 %na, %nr, %r
    ret %res
}

// =========================================================================
// 128-bit Division / Remainder (big-endian layout: [out+0]=hi, [out+8]=lo)
// =========================================================================

func @_u128_divmod(%out: ptr, %alo: i64, %ahi: i64, %blo: i64, %bhi: i64, %is_s: i32, %want_r: i32) -> void nounwind {
.entry:
    %z0 = const.i64 0
    %sa = cmp_lt_s.i64 %ahi, 0
    %sb = cmp_lt_s.i64 %bhi, 0
    %is_s_b = cmp_ne.i32 %is_s, 0
    %na = and.i8 %is_s_b, %sa
    %nb = and.i8 %is_s_b, %sb

    // abs(a)
    %nalo  = sub.i64 %z0, %alo [wrap]
    %acy   = cmp_ne.i64 %alo, 0
    %acy64 = zext.i64 %acy
    %nahi0 = sub.i64 %z0, %ahi [wrap]
    %nahi  = sub.i64 %nahi0, %acy64 [wrap]
    %ualo  = select.i64 %na, %nalo, %alo
    %uahi  = select.i64 %na, %nahi, %ahi

    // abs(b)
    %nblo  = sub.i64 %z0, %blo [wrap]
    %bcy   = cmp_ne.i64 %blo, 0
    %bcy64 = zext.i64 %bcy
    %nbhi0 = sub.i64 %z0, %bhi [wrap]
    %nbhi  = sub.i64 %nbhi0, %bcy64 [wrap]
    %ublo  = select.i64 %nb, %nblo, %blo
    %ubhi  = select.i64 %nb, %nbhi, %bhi

    jmp .loop(127, 0, 0, 0, 0)

.loop(%bit: i32, %qlo: i64, %qhi: i64, %rlo: i64, %rhi: i64):
    %done = cmp_lt_s.i32 %bit, 0
    br %done, .finish(%qlo, %qhi, %rlo, %rhi), .body

.body:
    %rhi1    = shl.i64 %rhi, 1 [mask]
    %rlo_top = shr.i64 %rlo, 63 [mask]
    %rhi2    = or.i64 %rhi1, %rlo_top
    %rlo1    = shl.i64 %rlo, 1 [mask]

    %ge64 = cmp_ge_s.i32 %bit, 64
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
    %nb_i = sub.i32 %bit, 1 [wrap]
    jmp .loop(%nb_i, %qlo_s, %qhi_s, %rlo_s, %rhi_s)

.finish(%fqlo: i64, %fqhi: i64, %frlo: i64, %frhi: i64):
    %wr_b    = cmp_ne.i32 %want_r, 0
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

    // Little-endian 128-bit memory layout: low 64-bit at +0, high 64-bit at +8!
    store.i64 %res_lo, %out, align 4
    %out_hi = ptr_add.i32 %out, 8
    store.i64 %res_hi, %out_hi, align 4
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
// 64-bit Software Atomics (single-core bare-metal, little-endian memory)
// =========================================================================

export func @__pir_atomic_load_8(%p: ptr, %out: ptr) -> void cc "c" nounwind {
.entry:
    %v = load.i64 %p, align 4
    store.i64 %v, %out, align 4
    ret
}

export func @__pir_atomic_store_8(%p: ptr, %lo: i32, %hi: i32) -> void cc "c" nounwind {
.entry:
    store.i32 %lo, %p, align 4
    %p4 = ptr_add.i32 %p, 4
    store.i32 %hi, %p4, align 4
    ret
}

export func @__pir_atomic_rmw_8(%p: ptr, %out: ptr, %op: i32, %lo: i32, %hi: i32) -> void cc "c" nounwind {
.entry:
    %old  = load.i64 %p, align 4
    %lo64 = zext.i64 %lo
    %hi64 = zext.i64 %hi
    %hi_s = shl.i64 %hi64, 32 [mask]
    %rhs  = or.i64 %hi_s, %lo64
    switch.i32 %op, default .do_xchg [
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
    store.i64 %old, %out, align 4
    store.i64 %nv, %p, align 4
    ret
}

export func @__pir_atomic_cmpxchg_8(%p: ptr, %out: ptr, %elo: i32, %ehi: i32, %nlo: i32, %nhi: i32) -> i8 cc "c" nounwind {
.entry:
    %old = load.i64 %p, align 4
    %e0  = zext.i64 %elo
    %e1  = zext.i64 %ehi
    %e2  = shl.i64 %e1, 32 [mask]
    %exp = or.i64 %e2, %e0
    %n0  = zext.i64 %nlo
    %n1  = zext.i64 %nhi
    %n2  = shl.i64 %n1, 32 [mask]
    %des = or.i64 %n2, %n0
    store.i64 %old, %out, align 4
    %eq = cmp_eq.i64 %old, %exp
    br %eq, .hit, .miss
.hit:
    store.i64 %des, %p, align 4
    ret 1
.miss:
    ret 0
}

// =========================================================================
// Shadow-Stack Exception Unwinder
// =========================================================================

export func @__pir_unwind_resume(%exn: ptr) -> void cc "c" noreturn {
.entry:
    %hp = addr @__pir_exc_head
    %f  = load.ptr %hp, align 4
    %fi = ptrtoint.i32 %f
    %is_null = cmp_eq.i32 %fi, 0
    br %is_null, .die, .resume
.die:
    call @_pir_xt_exit(132)
    trap
.resume:
    %prev = load.ptr %f, align 4
    store.ptr %prev, %hp, align 4
    %exn_slot = ptr_add.i32 %f, 4
    store.ptr %exn, %exn_slot, align 4
    %jb = ptr_add.i32 %f, 8
    call @__pir_longjmp(%jb, 1)
    trap
}

// =========================================================================
// Freestanding Memory / String / Heap / I/O Shims
// =========================================================================

export func @memcpy(%dst: ptr, %src: ptr, %n: i32) -> ptr cc "c" nounwind {
.entry:
    jmp .loop(0)
.loop(%i: i32):
    %done = cmp_ge_u.i32 %i, %n
    br %done, .exit, .body
.body:
    %sp = ptr_add.i32 %src, %i
    %dp = ptr_add.i32 %dst, %i
    %b  = load.i8 %sp, align 1
    store.i8 %b, %dp, align 1
    %ni = add.i32 %i, 1 [wrap]
    jmp .loop(%ni)
.exit:
    ret %dst
}

export func @memmove(%dst: ptr, %src: ptr, %n: i32) -> ptr cc "c" nounwind {
.entry:
    %di  = ptrtoint.i32 %dst
    %si  = ptrtoint.i32 %src
    %fwd = cmp_le_u.i32 %di, %si
    br %fwd, .floop(0), .bloop(%n)
.floop(%i: i32):
    %fdone = cmp_ge_u.i32 %i, %n
    br %fdone, .exit, .fbody
.fbody:
    %sp = ptr_add.i32 %src, %i
    %dp = ptr_add.i32 %dst, %i
    %b  = load.i8 %sp, align 1
    store.i8 %b, %dp, align 1
    %ni = add.i32 %i, 1 [wrap]
    jmp .floop(%ni)
.bloop(%j: i32):
    %bdone = cmp_eq.i32 %j, 0
    br %bdone, .exit, .bbody
.bbody:
    %k   = sub.i32 %j, 1 [wrap]
    %sp2 = ptr_add.i32 %src, %k
    %dp2 = ptr_add.i32 %dst, %k
    %b2  = load.i8 %sp2, align 1
    store.i8 %b2, %dp2, align 1
    jmp .bloop(%k)
.exit:
    ret %dst
}

export func @memset(%dst: ptr, %c: i32, %n: i32) -> ptr cc "c" nounwind {
.entry:
    %cb = trunc.i8 %c
    jmp .loop(0)
.loop(%i: i32):
    %done = cmp_ge_u.i32 %i, %n
    br %done, .exit, .body
.body:
    %dp = ptr_add.i32 %dst, %i
    store.i8 %cb, %dp, align 1
    %ni = add.i32 %i, 1 [wrap]
    jmp .loop(%ni)
.exit:
    ret %dst
}

export func @memcmp(%a: ptr, %b: ptr, %n: i32) -> i32 cc "c" nounwind {
.entry:
    jmp .loop(0)
.loop(%i: i32):
    %done = cmp_ge_u.i32 %i, %n
    br %done, .eq, .body
.body:
    %ap = ptr_add.i32 %a, %i
    %bp = ptr_add.i32 %b, %i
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
    %ni = add.i32 %i, 1 [wrap]
    jmp .loop(%ni)
.eq:
    ret 0
}

export func @strlen(%s: ptr) -> i64 cc "c" nounwind {
.entry:
    jmp .loop(0)
.loop(%i: i32):
    %p = ptr_add.i32 %s, %i
    %c = load.i8 %p, align 1
    %z = cmp_eq.i8 %c, 0
    br %z, .done, .step
.step:
    %ni = add.i32 %i, 1 [wrap]
    jmp .loop(%ni)
.done:
    %r64 = zext.i64 %i
    ret %r64
}

export func @malloc(%sz: i32) -> ptr cc "c" nounwind {
.entry:
    %cp   = addr @_heap_cur
    %off  = load.i32 %cp, align 4
    %zsz  = cmp_eq.i32 %sz, 0
    %sz1  = select.i32 %zsz, 1, %sz
    %a1   = add.i32 %sz1, 15 [wrap]
    %a2   = and.i32 %a1, -16
    %tot  = add.i32 %a2, 16 [wrap]
    %nxt  = add.i32 %off, %tot [wrap]
    %oom  = cmp_gt_u.i32 %nxt, 262144
    br %oom, .ret_null, .alloc
.ret_null:
    %z = inttoptr.ptr 0
    ret %z
.alloc:
    %base = addr @__heap_buf
    %cur  = ptr_add.i32 %base, %off
    store.i32 %sz1, %cur, align 4
    store.i32 %nxt, %cp, align 4
    %res  = ptr_add.i32 %cur, 16
    ret %res
}

export func @calloc(%n: i32, %sz: i32) -> ptr cc "c" nounwind {
.entry:
    %tot = mul.i32 %n, %sz [wrap]
    %p   = call @malloc(%tot)
    %pi  = ptrtoint.i32 %p
    %nz  = cmp_ne.i32 %pi, 0
    br %nz, .zero, .done
.zero:
    call @memset(%p, 0, %tot)
    jmp .done
.done:
    ret %p
}

export func @realloc(%p: ptr, %sz: i32) -> ptr cc "c" nounwind {
.entry:
    %sz0 = cmp_eq.i32 %sz, 0
    br %sz0, .ret_null, .nonzero
.ret_null:
    call @free(%p)
    %nullp = inttoptr.ptr 0
    ret %nullp
.nonzero:
    %pi = ptrtoint.i32 %p
    %z  = cmp_eq.i32 %pi, 0
    br %z, .just_malloc, .copy
.just_malloc:
    %m = call @malloc(%sz)
    ret %m
.copy:
    %hp     = ptr_add.i32 %p, -16
    %old_sz = load.i32 %hp, align 4
    %np     = call @malloc(%sz)
    %npi    = ptrtoint.i32 %np
    %fail   = cmp_eq.i32 %npi, 0
    br %fail, .done, .do_copy
.do_copy:
    %lt   = cmp_lt_u.i32 %old_sz, %sz
    %cp_n = select.i32 %lt, %old_sz, %sz
    call @memcpy(%np, %p, %cp_n)
    jmp .done
.done:
    ret %np
}

export func @free(%p: ptr) -> void cc "c" nounwind {
.entry:
    ret
}

export func @putchar(%c: i32) -> i32 cc "c" nounwind {
.entry:
    %b = and.i32 %c, 255
    call @_pir_xt_putc(%b)
    ret %b
}

export func @puts(%s: ptr) -> i32 cc "c" nounwind {
.entry:
    jmp .loop(0)
.loop(%i: i32):
    %p = ptr_add.i32 %s, %i
    %c = load.i8 %p, align 1
    %z = cmp_eq.i8 %c, 0
    br %z, .nl, .emit
.emit:
    %c32 = zext.i32 %c
    call @_pir_xt_putc(%c32)
    %ni = add.i32 %i, 1 [wrap]
    jmp .loop(%ni)
.nl:
    call @_pir_xt_putc(10)
    %tot = add.i32 %i, 1 [wrap]
    ret %tot
}

func @_print_str(%s: ptr) -> i32 nounwind {
.entry:
    jmp .loop(0)
.loop(%i: i32):
    %p = ptr_add.i32 %s, %i
    %c = load.i8 %p, align 1
    %z = cmp_eq.i8 %c, 0
    br %z, .done, .emit
.emit:
    %c32 = zext.i32 %c
    call @_pir_xt_putc(%c32)
    %ni = add.i32 %i, 1 [wrap]
    jmp .loop(%ni)
.done:
    ret %i
}

func @_print_uint(%v: i64, %base: i64, %upper: i32) -> i32 nounwind {
.entry:
    %z = cmp_eq.i64 %v, 0
    br %z, .zero, .conv
.zero:
    call @_pir_xt_putc(48)
    ret 1
.conv:
    %buf   = alloca [32 x i8], align 4
    %qp    = alloca i64, align 4
    %rp    = alloca i64, align 4
    %is_hi = cmp_ne.i32 %upper, 0
    %hi_p  = addr @_hex_hi
    %lo_p  = addr @_hex_lo
    %digs  = select.ptr %is_hi, %hi_p, %lo_p
    jmp .dloop(%v, 0)
.dloop(%cur: i64, %n: i32):
    %done = cmp_eq.i64 %cur, 0
    br %done, .ploop(%n), .dbody
.dbody:
    call @_u64_divmod(%cur, %base, %qp, %rp)
    %q  = load.i64 %qp, align 4
    %r  = load.i64 %rp, align 4
    %ri = trunc.i32 %r
    %dp = ptr_add.i32 %digs, %ri
    %ch = load.i8 %dp, align 1
    %bp = ptr_add.i32 %buf, %n
    store.i8 %ch, %bp, align 1
    %nn = add.i32 %n, 1 [wrap]
    jmp .dloop(%q, %nn)
.ploop(%k: i32):
    %pdone = cmp_eq.i32 %k, 0
    br %pdone, .ret_n(%n), .pbody
.pbody:
    %k1   = sub.i32 %k, 1 [wrap]
    %bp2  = ptr_add.i32 %buf, %k1
    %ch2  = load.i8 %bp2, align 1
    %ch32 = zext.i32 %ch2
    call @_pir_xt_putc(%ch32)
    jmp .ploop(%k1)
.ret_n(%cnt: i32):
    ret %cnt
}

func @_print_double(%v0: f64, %prec0: i32) -> i32 nounwind {
.entry:
    %isnan = fcmp_une.f64 %v0, %v0
    br %isnan, .p_nan, .chk_sign
.p_nan:
    %sn = addr @_str_nan
    %nn = call @_print_str(%sn)
    ret %nn
.chk_sign:
    %bits   = bitcast.i64 %v0
    %sgn    = shr.i64 %bits, 63 [mask]
    %is_neg = cmp_ne.i64 %sgn, 0
    br %is_neg, .do_neg, .chk_inf(%v0, 0)
.do_neg:
    call @_pir_xt_putc(45)
    %nv = fneg.f64 %v0
    jmp .chk_inf(%nv, 1)
.chk_inf(%v: f64, %n0: i32):
    %big    = const.f64 4000000000.0
    %is_inf = fcmp_ogt.f64 %v, %big
    br %is_inf, .p_inf, .do_num
.p_inf:
    %si = addr @_str_inf
    %ni = call @_print_str(%si)
    %ti = add.i32 %n0, %ni [wrap]
    ret %ti
.do_num:
    %p_neg = cmp_lt_s.i32 %prec0, 0
    %p1    = select.i32 %p_neg, 6, %prec0
    %p_hi  = cmp_gt_s.i32 %p1, 9
    %prec  = select.i32 %p_hi, 9, %p1
    jmp .sloop(0, 1)
.sloop(%si2: i32, %sc: i32):
    %sdone = cmp_ge_s.i32 %si2, %prec
    br %sdone, .fmt(%sc), .sbody
.sbody:
    %sc2 = mul.i32 %sc, 10 [wrap]
    %si3 = add.i32 %si2, 1 [wrap]
    jmp .sloop(%si3, %sc2)
.fmt(%iscale: i32):
    %ipart0   = fptoui.i32 %v [sat]
    %ip_f     = uitofp.f64 %ipart0
    %frac     = fsub.f64 %v, %ip_f
    %sc_f     = uitofp.f64 %iscale
    %fs       = fmul.f64 %frac, %sc_f
    %half     = const.f64 0.5
    %fs2      = fadd.f64 %fs, %half
    %fpart0   = fptoui.i32 %fs2 [sat]
    %ovf      = cmp_ge_u.i32 %fpart0, %iscale
    %fpart_ov = sub.i32 %fpart0, %iscale [wrap]
    %ipart_ov = add.i32 %ipart0, 1 [wrap]
    %fpart    = select.i32 %ovf, %fpart_ov, %fpart0
    %ipart    = select.i32 %ovf, %ipart_ov, %ipart0

    %ip64  = zext.i64 %ipart
    %n1    = call @_print_uint(%ip64, 10, 0)
    %tot1  = add.i32 %n0, %n1 [wrap]
    %has_p = cmp_gt_s.i32 %prec, 0
    br %has_p, .do_frac, .done(%tot1)
.do_frac:
    call @_pir_xt_putc(46)
    %tot2 = add.i32 %tot1, 1 [wrap]
    %fbuf = alloca [16 x i8], align 4
    %pm1  = sub.i32 %prec, 1 [wrap]
    jmp .floop(%pm1, %fpart)
.floop(%fi: i32, %fpv: i32):
    %fdone = cmp_lt_s.i32 %fi, 0
    br %fdone, .fprint(0), .fbody
.fbody:
    %dig = rem_u.i32 %fpv, 10
    %fpn = div_u.i32 %fpv, 10
    %ch  = add.i32 %dig, 48 [wrap]
    %ch8 = trunc.i8 %ch
    %bp  = ptr_add.i32 %fbuf, %fi
    store.i8 %ch8, %bp, align 1
    %fi2 = sub.i32 %fi, 1 [wrap]
    jmp .floop(%fi2, %fpn)
.fprint(%pi: i32):
    %pdone = cmp_ge_s.i32 %pi, %prec
    br %pdone, .frac_end, .fpbody
.fpbody:
    %bp2 = ptr_add.i32 %fbuf, %pi
    %c8  = load.i8 %bp2, align 1
    %c32 = zext.i32 %c8
    call @_pir_xt_putc(%c32)
    %pi2 = add.i32 %pi, 1 [wrap]
    jmp .fprint(%pi2)
.frac_end:
    %tot3 = add.i32 %tot2, %prec [wrap]
    jmp .done(%tot3)
.done(%res: i32):
    ret %res
}

export func @printf(%fmt: ptr, ...) -> i32 cc "c" nounwind {
.entry:
    %ap = alloca va_list
    va_start %ap
    jmp .loop(%fmt, 0)

.loop(%s: ptr, %tot: i32):
    %c = load.i8 %s, align 1
    %z = cmp_eq.i8 %c, 0
    br %z, .finish(%tot), .check_pct

.check_pct:
    %is_pct = cmp_eq.i8 %c, 37
    br %is_pct, .spec_start, .plain

.plain:
    %c32 = zext.i32 %c
    call @_pir_xt_putc(%c32)
    %s1 = ptr_add.i32 %s, 1
    %t1 = add.i32 %tot, 1 [wrap]
    jmp .loop(%s1, %t1)

.spec_start:
    %s2    = ptr_add.i32 %s, 1
    %c2    = load.i8 %s2, align 1
    %is_p2 = cmp_eq.i8 %c2, 37
    br %is_p2, .emit_pct, .skip_flags(%s2)

.emit_pct:
    call @_pir_xt_putc(37)
    %s3 = ptr_add.i32 %s2, 1
    %t2 = add.i32 %tot, 1 [wrap]
    jmp .loop(%s3, %t2)

.skip_flags(%sf: ptr):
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
    br %is_fl, .sf_next, .skip_width(%sf)
.sf_next:
    %sf2 = ptr_add.i32 %sf, 1
    jmp .skip_flags(%sf2)

.skip_width(%sw: ptr):
    %cw  = load.i8 %sw, align 1
    %ge0 = cmp_ge_u.i8 %cw, 48
    %le9 = cmp_le_u.i8 %cw, 57
    %isd = and.i8 %ge0, %le9
    br %isd, .sw_next, .check_dot(%sw)
.sw_next:
    %sw2 = ptr_add.i32 %sw, 1
    jmp .skip_width(%sw2)

.check_dot(%sd: ptr):
    %cd     = load.i8 %sd, align 1
    %is_dot = cmp_eq.i8 %cd, 46
    br %is_dot, .dot_start, .check_len(%sd, -1)
.dot_start:
    %sd1 = ptr_add.i32 %sd, 1
    jmp .prec_loop(%sd1, 0)
.prec_loop(%sp: ptr, %pr: i32):
    %cp   = load.i8 %sp, align 1
    %pge  = cmp_ge_u.i8 %cp, 48
    %ple  = cmp_le_u.i8 %cp, 57
    %pisd = and.i8 %pge, %ple
    br %pisd, .prec_step, .check_len(%sp, %pr)
.prec_step:
    %pr10 = mul.i32 %pr, 10 [wrap]
    %cp32 = zext.i32 %cp
    %dv   = sub.i32 %cp32, 48 [wrap]
    %prn  = add.i32 %pr10, %dv [wrap]
    %sp2  = ptr_add.i32 %sp, 1
    jmp .prec_loop(%sp2, %prn)

.check_len(%sl: ptr, %prec_l: i32):
    %cl   = load.i8 %sl, align 1
    %is_l = cmp_eq.i8 %cl, 108
    br %is_l, .len_l1, .dispatch(%sl, %prec_l, 0)
.len_l1:
    %sl1    = ptr_add.i32 %sl, 1
    %cl1    = load.i8 %sl1, align 1
    %is_ll1 = cmp_eq.i8 %cl1, 108
    br %is_ll1, .len_l2, .dispatch(%sl1, %prec_l, 0)
.len_l2:
    %sl2 = ptr_add.i32 %sl1, 1
    jmp .dispatch(%sl2, %prec_l, 1)

.dispatch(%sc: ptr, %prec: i32, %is_ll: i32):
    %cc    = load.i8 %sc, align 1
    %snext = ptr_add.i32 %sc, 1
    %cc32  = zext.i32 %cc
    switch.i32 %cc32, default .loop(%snext, %tot) [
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
    %ll_b = cmp_ne.i32 %is_ll, 0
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
    call @_pir_xt_putc(45)
    %z64 = const.i64 0
    %ab  = sub.i64 %z64, %dv2 [wrap]
    %nd  = call @_print_uint(%ab, 10, 0)
    %nt1 = add.i32 %tot, 1 [wrap]
    %nt2 = add.i32 %nt1, %nd [wrap]
    jmp .loop(%snext, %nt2)
.d_pos:
    %np  = call @_print_uint(%dv2, 10, 0)
    %ntp = add.i32 %tot, %np [wrap]
    jmp .loop(%snext, %ntp)

.fmt_u:
    %ull_b = cmp_ne.i32 %is_ll, 0
    br %ull_b, .u_64, .u_32
.u_64:
    %uv64 = va_arg.i64 %ap
    jmp .u_emit(%uv64)
.u_32:
    %uv32 = va_arg.i32 %ap
    %uz64 = zext.i64 %uv32
    jmp .u_emit(%uz64)
.u_emit(%uv: i64):
    %nu  = call @_print_uint(%uv, 10, 0)
    %ntu = add.i32 %tot, %nu [wrap]
    jmp .loop(%snext, %ntu)

.fmt_x:
    %xll_b = cmp_ne.i32 %is_ll, 0
    br %xll_b, .x_64, .x_32
.x_64:
    %xv64 = va_arg.i64 %ap
    jmp .x_emit(%xv64, 0)
.x_32:
    %xv32 = va_arg.i32 %ap
    %xz64 = zext.i64 %xv32
    jmp .x_emit(%xz64, 0)
.fmt_X:
    %Xll_b = cmp_ne.i32 %is_ll, 0
    br %Xll_b, .X_64, .X_32
.X_64:
    %Xv64 = va_arg.i64 %ap
    jmp .x_emit(%Xv64, 1)
.X_32:
    %Xv32 = va_arg.i32 %ap
    %Xz64 = zext.i64 %Xv32
    jmp .x_emit(%Xz64, 1)
.x_emit(%xv: i64, %up: i32):
    %nx  = call @_print_uint(%xv, 16, %up)
    %ntx = add.i32 %tot, %nx [wrap]
    jmp .loop(%snext, %ntx)

.fmt_f:
    %fv  = va_arg.f64 %ap
    %nf  = call @_print_double(%fv, %prec)
    %ntf = add.i32 %tot, %nf [wrap]
    jmp .loop(%snext, %ntf)

.fmt_c:
    %cv  = va_arg.i32 %ap
    %cb  = and.i32 %cv, 255
    call @_pir_xt_putc(%cb)
    %ntc = add.i32 %tot, 1 [wrap]
    jmp .loop(%snext, %ntc)

.fmt_s:
    %sv  = va_arg.ptr %ap
    %svi = ptrtoint.i32 %sv
    %sn  = cmp_eq.i32 %svi, 0
    %np0 = addr @_str_null
    %str = select.ptr %sn, %np0, %sv
    %ns  = call @_print_str(%str)
    %nts = add.i32 %tot, %ns [wrap]
    jmp .loop(%snext, %nts)

.finish(%final: i32):
    va_end %ap
    ret %final
}

export func @exit(%code: i32) -> void cc "c" noreturn {
.entry:
    %c = and.i32 %code, 255
    call @_pir_xt_exit(%c)
    trap
}

export func @abort() -> void cc "c" noreturn {
.entry:
    call @_pir_xt_exit(132)
    trap
}

// =========================================================================
// IEEE-754 Math Libcalls (sqrt/fma/trunc/floor/ceil/round for f32 & f64)
// =========================================================================

export func @fma(%a: f64, %b: f64, %c: f64) -> f64 cc "c" nounwind {
.entry:
    %p = fmul.f64 %a, %b
    %r = fadd.f64 %p, %c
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

export func @sqrt(%x: f64) -> f64 cc "c" nounwind {
.entry:
    %is_nan = fcmp_une.f64 %x, %x
    br %is_nan, .ret_x, .chk_zero
.chk_zero:
    %z0 = const.f64 0.0
    %eq0 = fcmp_oeq.f64 %x, %z0
    br %eq0, .ret_x, .chk_neg
.chk_neg:
    %lt0 = fcmp_olt.f64 %x, %z0
    br %lt0, .ret_nan, .chk_inf
.chk_inf:
    %bits = bitcast.i64 %x
    %infb = const.i64 0x7ff0000000000000
    %is_inf = cmp_eq.i64 %bits, %infb
    br %is_inf, .ret_x, .newton_init
.ret_nan:
    %nanv = const.f64 nan
    ret %nanv
.ret_x:
    ret %x
.newton_init:
    %h0 = shr.i64 %bits, 1 [mask]
    %bias = const.i64 0x1ff8000000000000
    %g0b = add.i64 %h0, %bias [wrap]
    %g0 = bitcast.f64 %g0b
    jmp .nloop(0, %g0)
.nloop(%i: i32, %g: f64):
    %done = cmp_ge_s.i32 %i, 8
    br %done, .ndone, .nstep
.nstep:
    %q  = fdiv.f64 %x, %g
    %s  = fadd.f64 %g, %q
    %hf = const.f64 0.5
    %gn = fmul.f64 %s, %hf
    %ni = add.i32 %i, 1 [wrap]
    jmp .nloop(%ni, %gn)
.ndone:
    ret %g
}

export func @sqrtf(%x: f32) -> f32 cc "c" nounwind {
.entry:
    %d = fpext.f64 %x
    %s = call @sqrt(%d)
    %r = fptrunc.f32 %s
    ret %r
}

export func @trunc(%x: f64) -> f64 cc "c" nounwind {
.entry:
    %b   = bitcast.i64 %x
    %e0  = shr.i64 %b, 52 [mask]
    %exp = and.i64 %e0, 2047
    %e_i = trunc.i32 %exp
    %unb = sub.i32 %e_i, 1023 [wrap]
    %lt0 = cmp_lt_s.i32 %unb, 0
    br %lt0, .ret_sz, .chk_big
.ret_sz:
    %smask = const.i64 0x8000000000000000
    %sb = and.i64 %b, %smask
    %sz = bitcast.f64 %sb
    ret %sz
.chk_big:
    %ge52 = cmp_ge_s.i32 %unb, 52
    br %ge52, .ret_x, .mask_frac
.ret_x:
    ret %x
.mask_frac:
    %fb  = sub.i32 52, %unb [wrap]
    %fb6 = zext.i64 %fb
    %one = const.i64 1
    %sh  = shl.i64 %one, %fb6 [mask]
    %fm  = sub.i64 %sh, 1 [wrap]
    %all = const.i64 -1
    %km  = xor.i64 %fm, %all
    %rb  = and.i64 %b, %km
    %rf  = bitcast.f64 %rb
    ret %rf
}

export func @floor(%x: f64) -> f64 cc "c" nounwind {
.entry:
    %t = call @trunc(%x)
    %lt = fcmp_olt.f64 %x, %t
    br %lt, .sub1, .done
.sub1:
    %one = const.f64 1.0
    %r = fsub.f64 %t, %one
    ret %r
.done:
    ret %t
}

export func @ceil(%x: f64) -> f64 cc "c" nounwind {
.entry:
    %t = call @trunc(%x)
    %gt = fcmp_ogt.f64 %x, %t
    br %gt, .add1, .done
.add1:
    %one = const.f64 1.0
    %r = fadd.f64 %t, %one
    ret %r
.done:
    ret %t
}

export func @round(%x: f64) -> f64 cc "c" nounwind {
.entry:
    %u    = bitcast.i64 %x
    %es   = shr.i64 %u, 52 [mask]
    %em   = and.i64 %es, 2047
    %e32  = trunc.i32 %em
    %exp  = sub.i32 %e32, 1023 [wrap]
    %sm   = const.i64 -9223372036854775808
    %sbit = and.i64 %u, %sm
    %ge52 = cmp_ge_s.i32 %exp, 52
    br %ge52, .ret_x, .chk_m1
.ret_x:
    ret %x
.chk_m1:
    %ltm1 = cmp_lt_s.i32 %exp, -1
    br %ltm1, .ret_sz, .chk_eqm1
.ret_sz:
    %sf = bitcast.f64 %sbit
    ret %sf
.chk_eqm1:
    %eqm1 = cmp_eq.i32 %exp, -1
    br %eqm1, .ret_s1, .normal
.ret_s1:
    %p1  = const.i64 4607182418800017408
    %s1  = or.i64 %sbit, %p1
    %s1f = bitcast.f64 %s1
    ret %s1f
.normal:
    %sh   = sub.i32 52, %exp [wrap]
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

export func @truncf(%x: f32) -> f32 cc "c" nounwind {
.entry:
    %d = fpext.f64 %x
    %t = call @trunc(%d)
    %r = fptrunc.f32 %t
    ret %r
}

export func @floorf(%x: f32) -> f32 cc "c" nounwind {
.entry:
    %d = fpext.f64 %x
    %t = call @floor(%d)
    %r = fptrunc.f32 %t
    ret %r
}

export func @ceilf(%x: f32) -> f32 cc "c" nounwind {
.entry:
    %d = fpext.f64 %x
    %t = call @ceil(%d)
    %r = fptrunc.f32 %t
    ret %r
}

export func @roundf(%x: f32) -> f32 cc "c" nounwind {
.entry:
    %d = fpext.f64 %x
    %t = call @round(%d)
    %r = fptrunc.f32 %t
    ret %r
}

// =========================================================================
// 128-bit Atomic Helpers (Little-Endian: word 0 = lo, word 1 = hi)
// =========================================================================

export func @__pir_atomic_load_16(%p: ptr, %out: ptr, %ord: i32) -> void cc "c" nounwind {
.entry:
    call @memcpy(%out, %p, 16)
    ret
}

export func @__pir_atomic_store_16(%p: ptr, %val: ptr, %ord: i32) -> void cc "c" nounwind {
.entry:
    call @memcpy(%p, %val, 16)
    ret
}

export func @__pir_atomic_rmw_16(%op: i32, %p: ptr, %val: ptr, %out: ptr, %ord: i32) -> void cc "c" nounwind {
.entry:
    %o0 = load.i64 %p, align 4
    %p8 = ptr_add.i32 %p, 8
    %o1 = load.i64 %p8, align 4
    %v0 = load.i64 %val, align 4
    %val8 = ptr_add.i32 %val, 8
    %v1 = load.i64 %val8, align 4
    store.i64 %o0, %out, align 4
    %out8 = ptr_add.i32 %out, 8
    store.i64 %o1, %out8, align 4
    switch.i32 %op, default .done(%o0, %o1) [
        0 -> .op_add,
        1 -> .op_sub,
        2 -> .op_and,
        3 -> .op_or,
        4 -> .op_xor,
        5 -> .op_xchg
    ]
.op_add:
    %a0 = add.i64 %o0, %v0 [wrap]
    %c0 = cmp_lt_u.i64 %a0, %o0
    %c64 = zext.i64 %c0
    %a1a = add.i64 %o1, %v1 [wrap]
    %a1 = add.i64 %a1a, %c64 [wrap]
    jmp .done(%a0, %a1)
.op_sub:
    %s0 = sub.i64 %o0, %v0 [wrap]
    %b0 = cmp_lt_u.i64 %o0, %v0
    %b64 = zext.i64 %b0
    %s1a = sub.i64 %o1, %v1 [wrap]
    %s1 = sub.i64 %s1a, %b64 [wrap]
    jmp .done(%s0, %s1)
.op_and:
    %n0 = and.i64 %o0, %v0
    %n1 = and.i64 %o1, %v1
    jmp .done(%n0, %n1)
.op_or:
    %r0 = or.i64 %o0, %v0
    %r1 = or.i64 %o1, %v1
    jmp .done(%r0, %r1)
.op_xor:
    %x0 = xor.i64 %o0, %v0
    %x1 = xor.i64 %o1, %v1
    jmp .done(%x0, %x1)
.op_xchg:
    jmp .done(%v0, %v1)
.done(%w0: i64, %w1: i64):
    store.i64 %w0, %p, align 4
    store.i64 %w1, %p8, align 4
    ret
}

export func @__pir_atomic_cmpxchg_16(%p: ptr, %exp: ptr, %des: ptr, %out: ptr, %so: i32, %fo: i32) -> i8 cc "c" nounwind {
.entry:
    call @memcpy(%out, %p, 16)
    %c = call @memcmp(%p, %exp, 16)
    %eq = cmp_eq.i32 %c, 0
    br %eq, .do_store, .fail
.do_store:
    call @memcpy(%p, %des, 16)
    ret 1
.fail:
    ret 0
}
