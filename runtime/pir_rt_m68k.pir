; Copyright (c) 2026 Ummon Karpe
; SPDX-License-Identifier: MIT
;
; Freestanding PIR runtime library for bare-metal Motorola 68040 (m68k-unknown-elf),
; compiled directly by pirc itself!

.target "m68k-unknown-elf"

.tls weak @__pir_exc_head, ptr, align 4
    .ptr null
.enddata
.data @__heap_buf, array(262144, i8), align 16
    .zero
.enddata
.data @_heap_cur, i32, align 4
    .i32 0
.enddata
.rodata @_hex_lo, align 1
    .bytes "0123456789abcdef", 0
.enddata
.rodata @_hex_hi, align 1
    .bytes "0123456789ABCDEF", 0
.enddata
.rodata @_str_nan, align 1
    .bytes "nan", 0
.enddata
.rodata @_str_inf, align 1
    .bytes "inf", 0
.enddata
.rodata @_str_null, align 1
    .bytes "(null)", 0
.enddata

.proc extern @_pir_m68k_putc (%ch: i32) : void, cc "c", nounwind

.proc extern @_pir_m68k_exit (%code: i32) : void, cc "c", noreturn

.proc extern @__pir_longjmp (%jb: ptr, %val: i32) : void, cc "c", noreturn

.proc @_u64_divmod (%a: i64, %b: i64, %q_out: ptr, %r_out: ptr) : void, nounwind
entry:
    jmp loop(63, 0, 0)
loop (%bit: i32, %q: i64, %r: i64):
    %done = cmp_lt_s.i32 %bit, 0
    br %done, finish, body
body:
    %r1 = shl.i64 %r, 1
    %b64 = zext.i64 %bit
    %sh = shr.i64 %a, %b64
    %abit = and.i64 %sh, 1
    %r2 = or.i64 %r1, %abit
    %ge = cmp_ge_u.i64 %r2, %b
    br %ge, sub_b, next(%q, %r2)
sub_b:
    %r3 = sub.i64 %r2, %b
    %one = const.i64 1
    %bitm = shl.i64 %one, %b64
    %q2 = or.i64 %q, %bitm
    jmp next(%q2, %r3)
next (%qn: i64, %rn: i64):
    %nb = sub.i32 %bit, 1
    jmp loop(%nb, %qn, %rn)
finish:
    store.i64 %q, %q_out, align 4
    store.i64 %r, %r_out, align 4
    ret
.endproc

.proc export @__udivdi3 (%a: i64, %b: i64) : i64, cc "c", nounwind
entry:
    %qp = alloca i64, align 4
    %rp = alloca i64, align 4
    call @_u64_divmod(%a, %b, %qp, %rp)
    %q = load.i64 %qp, align 4
    ret %q
.endproc

.proc export @__umoddi3 (%a: i64, %b: i64) : i64, cc "c", nounwind
entry:
    %qp = alloca i64, align 4
    %rp = alloca i64, align 4
    call @_u64_divmod(%a, %b, %qp, %rp)
    %r = load.i64 %rp, align 4
    ret %r
.endproc

.proc export @__divdi3 (%a: i64, %b: i64) : i64, cc "c", nounwind
entry:
    %na = cmp_lt_s.i64 %a, 0
    %nb = cmp_lt_s.i64 %b, 0
    %z0 = const.i64 0
    %ma = sub.i64 %z0, %a
    %mb = sub.i64 %z0, %b
    %ua = select.i64 %na, %ma, %a
    %ub = select.i64 %nb, %mb, %b
    %qp = alloca i64, align 4
    %rp = alloca i64, align 4
    call @_u64_divmod(%ua, %ub, %qp, %rp)
    %q = load.i64 %qp, align 4
    %neg = xor.i8 %na, %nb
    %nq = sub.i64 %z0, %q
    %res = select.i64 %neg, %nq, %q
    ret %res
.endproc

.proc export @__moddi3 (%a: i64, %b: i64) : i64, cc "c", nounwind
entry:
    %na = cmp_lt_s.i64 %a, 0
    %nb = cmp_lt_s.i64 %b, 0
    %z0 = const.i64 0
    %ma = sub.i64 %z0, %a
    %mb = sub.i64 %z0, %b
    %ua = select.i64 %na, %ma, %a
    %ub = select.i64 %nb, %mb, %b
    %qp = alloca i64, align 4
    %rp = alloca i64, align 4
    call @_u64_divmod(%ua, %ub, %qp, %rp)
    %r = load.i64 %rp, align 4
    %nr = sub.i64 %z0, %r
    %res = select.i64 %na, %nr, %r
    ret %res
.endproc

.proc @_u128_divmod (%out: ptr, %alo: i64, %ahi: i64, %blo: i64, %bhi: i64, %is_s: i32, %want_r: i32) : void, nounwind
entry:
    %z0 = const.i64 0
    %sa = cmp_lt_s.i64 %ahi, 0
    %sb = cmp_lt_s.i64 %bhi, 0
    %is_s_b = cmp_ne.i32 %is_s, 0
    %na = and.i8 %is_s_b, %sa
    %nb = and.i8 %is_s_b, %sb
    %nalo = sub.i64 %z0, %alo
    %acy = cmp_ne.i64 %alo, 0
    %acy64 = zext.i64 %acy
    %nahi0 = sub.i64 %z0, %ahi
    %nahi = sub.i64 %nahi0, %acy64
    %ualo = select.i64 %na, %nalo, %alo
    %uahi = select.i64 %na, %nahi, %ahi
    %nblo = sub.i64 %z0, %blo
    %bcy = cmp_ne.i64 %blo, 0
    %bcy64 = zext.i64 %bcy
    %nbhi0 = sub.i64 %z0, %bhi
    %nbhi = sub.i64 %nbhi0, %bcy64
    %ublo = select.i64 %nb, %nblo, %blo
    %ubhi = select.i64 %nb, %nbhi, %bhi
    jmp loop(127, 0, 0, 0, 0)
loop (%bit: i32, %qlo: i64, %qhi: i64, %rlo: i64, %rhi: i64):
    %done = cmp_lt_s.i32 %bit, 0
    br %done, finish(%qlo, %qhi, %rlo, %rhi), body
body:
    %rhi1 = shl.i64 %rhi, 1
    %rlo_top = shr.i64 %rlo, 63
    %rhi2 = or.i64 %rhi1, %rlo_top
    %rlo1 = shl.i64 %rlo, 1
    %ge64 = cmp_ge_s.i32 %bit, 64
    %b64 = zext.i64 %bit
    %bm64 = sub.i64 %b64, 64
    %ah_s = shr.i64 %uahi, %bm64
    %al_s = shr.i64 %ualo, %b64
    %asrc = select.i64 %ge64, %ah_s, %al_s
    %abit = and.i64 %asrc, 1
    %rlo2 = or.i64 %rlo1, %abit
    %gt_hi = cmp_gt_u.i64 %rhi2, %ubhi
    %eq_hi = cmp_eq.i64 %rhi2, %ubhi
    %ge_lo = cmp_ge_u.i64 %rlo2, %ublo
    %eq_ge = and.i8 %eq_hi, %ge_lo
    %can_s = or.i8 %gt_hi, %eq_ge
    br %can_s, do_sub, step(%qlo, %qhi, %rlo2, %rhi2)
do_sub:
    %bw = cmp_lt_u.i64 %rlo2, %ublo
    %bw64 = zext.i64 %bw
    %rlo3 = sub.i64 %rlo2, %ublo
    %rhi3a = sub.i64 %rhi2, %ubhi
    %rhi3 = sub.i64 %rhi3a, %bw64
    %one = const.i64 1
    %mhi = shl.i64 %one, %bm64
    %mlo = shl.i64 %one, %b64
    %qhi2 = or.i64 %qhi, %mhi
    %qlo2 = or.i64 %qlo, %mlo
    %qhi_n = select.i64 %ge64, %qhi2, %qhi
    %qlo_n = select.i64 %ge64, %qlo, %qlo2
    jmp step(%qlo_n, %qhi_n, %rlo3, %rhi3)
step (%qlo_s: i64, %qhi_s: i64, %rlo_s: i64, %rhi_s: i64):
    %nb_i = sub.i32 %bit, 1
    jmp loop(%nb_i, %qlo_s, %qhi_s, %rlo_s, %rhi_s)
finish (%fqlo: i64, %fqhi: i64, %frlo: i64, %frhi: i64):
    %wr_b = cmp_ne.i32 %want_r, 0
    %res_lo0 = select.i64 %wr_b, %frlo, %fqlo
    %res_hi0 = select.i64 %wr_b, %frhi, %fqhi
    %qneg = xor.i8 %na, %nb
    %rneg = select.i8 %wr_b, %na, %qneg
    %nlo = sub.i64 %z0, %res_lo0
    %ncy = cmp_ne.i64 %res_lo0, 0
    %ncy64 = zext.i64 %ncy
    %nhi0 = sub.i64 %z0, %res_hi0
    %nhi = sub.i64 %nhi0, %ncy64
    %res_lo = select.i64 %rneg, %nlo, %res_lo0
    %res_hi = select.i64 %rneg, %nhi, %res_hi0
    store.i64 %res_hi, %out, align 4
    %out_lo = ptr_add.i32 %out, 8
    store.i64 %res_lo, %out_lo, align 4
    ret
.endproc

.proc export @__pir_divti3 (%out: ptr, %alo: i64, %ahi: i64, %blo: i64, %bhi: i64) : void, cc "c", nounwind
entry:
    call @_u128_divmod(%out, %alo, %ahi, %blo, %bhi, 1, 0)
    ret
.endproc

.proc export @__pir_udivti3 (%out: ptr, %alo: i64, %ahi: i64, %blo: i64, %bhi: i64) : void, cc "c", nounwind
entry:
    call @_u128_divmod(%out, %alo, %ahi, %blo, %bhi, 0, 0)
    ret
.endproc

.proc export @__pir_modti3 (%out: ptr, %alo: i64, %ahi: i64, %blo: i64, %bhi: i64) : void, cc "c", nounwind
entry:
    call @_u128_divmod(%out, %alo, %ahi, %blo, %bhi, 1, 1)
    ret
.endproc

.proc export @__pir_umodti3 (%out: ptr, %alo: i64, %ahi: i64, %blo: i64, %bhi: i64) : void, cc "c", nounwind
entry:
    call @_u128_divmod(%out, %alo, %ahi, %blo, %bhi, 0, 1)
    ret
.endproc

.proc export @__pir_atomic_load_8 (%p: ptr, %out: ptr) : void, cc "c", nounwind
entry:
    %v = load.i64 %p, align 4
    store.i64 %v, %out, align 4
    ret
.endproc

.proc export @__pir_atomic_store_8 (%p: ptr, %lo: i32, %hi: i32) : void, cc "c", nounwind
entry:
    store.i32 %hi, %p, align 4
    %p4 = ptr_add.i32 %p, 4
    store.i32 %lo, %p4, align 4
    ret
.endproc

.proc export @__pir_atomic_rmw_8 (%p: ptr, %out: ptr, %op: i32, %lo: i32, %hi: i32) : void, cc "c", nounwind
entry:
    %old = load.i64 %p, align 4
    %lo64 = zext.i64 %lo
    %hi64 = zext.i64 %hi
    %hi_s = shl.i64 %hi64, 32
    %rhs = or.i64 %hi_s, %lo64
    switch.i32 %op, do_xchg
        .case 0, do_add
        .case 1, do_sub
        .case 2, do_and
        .case 3, do_or
        .case 4, do_xor
        .case 5, do_xchg
    .endswitch
do_add:
    %v0 = add.i64 %old, %rhs
    jmp done(%v0)
do_sub:
    %v1 = sub.i64 %old, %rhs
    jmp done(%v1)
do_and:
    %v2 = and.i64 %old, %rhs
    jmp done(%v2)
do_or:
    %v3 = or.i64 %old, %rhs
    jmp done(%v3)
do_xor:
    %v4 = xor.i64 %old, %rhs
    jmp done(%v4)
do_xchg:
    jmp done(%rhs)
done (%nv: i64):
    store.i64 %old, %out, align 4
    store.i64 %nv, %p, align 4
    ret
.endproc

.proc export @__pir_atomic_cmpxchg_8 (%p: ptr, %out: ptr, %elo: i32, %ehi: i32, %nlo: i32, %nhi: i32) : i8, cc "c", nounwind
entry:
    %old = load.i64 %p, align 4
    %e0 = zext.i64 %elo
    %e1 = zext.i64 %ehi
    %e2 = shl.i64 %e1, 32
    %exp = or.i64 %e2, %e0
    %n0 = zext.i64 %nlo
    %n1 = zext.i64 %nhi
    %n2 = shl.i64 %n1, 32
    %des = or.i64 %n2, %n0
    store.i64 %old, %out, align 4
    %eq = cmp_eq.i64 %old, %exp
    br %eq, hit, miss
hit:
    store.i64 %des, %p, align 4
    ret 1
miss:
    ret 0
.endproc

.proc export @__pir_unwind_resume (%exn: ptr) : void, cc "c", noreturn
entry:
    %hp = addr @__pir_exc_head
    %f = load.ptr %hp, align 4
    %fi = ptrtoint.i32 %f
    %is_null = cmp_eq.i32 %fi, 0
    br %is_null, die, resume
die:
    call @_pir_m68k_exit(132)
    trap
resume:
    %prev = load.ptr %f, align 4
    store.ptr %prev, %hp, align 4
    %exn_slot = ptr_add.i32 %f, 4
    store.ptr %exn, %exn_slot, align 4
    %jb = ptr_add.i32 %f, 8
    call @__pir_longjmp(%jb, 1)
    trap
.endproc

.proc export @memcpy (%dst: ptr, %src: ptr, %n: i32) : ptr, cc "c", nounwind
entry:
    jmp loop(0)
loop (%i: i32):
    %done = cmp_ge_u.i32 %i, %n
    br %done, exit, body
body:
    %sp = ptr_add.i32 %src, %i
    %dp = ptr_add.i32 %dst, %i
    %b = load.i8 %sp, align 1
    store.i8 %b, %dp, align 1
    %ni = add.i32 %i, 1
    jmp loop(%ni)
exit:
    ret %dst
.endproc

.proc export @memmove (%dst: ptr, %src: ptr, %n: i32) : ptr, cc "c", nounwind
entry:
    %di = ptrtoint.i32 %dst
    %si = ptrtoint.i32 %src
    %fwd = cmp_le_u.i32 %di, %si
    br %fwd, floop(0), bloop(%n)
floop (%i: i32):
    %fdone = cmp_ge_u.i32 %i, %n
    br %fdone, exit, fbody
fbody:
    %sp = ptr_add.i32 %src, %i
    %dp = ptr_add.i32 %dst, %i
    %b = load.i8 %sp, align 1
    store.i8 %b, %dp, align 1
    %ni = add.i32 %i, 1
    jmp floop(%ni)
bloop (%j: i32):
    %bdone = cmp_eq.i32 %j, 0
    br %bdone, exit, bbody
bbody:
    %k = sub.i32 %j, 1
    %sp2 = ptr_add.i32 %src, %k
    %dp2 = ptr_add.i32 %dst, %k
    %b2 = load.i8 %sp2, align 1
    store.i8 %b2, %dp2, align 1
    jmp bloop(%k)
exit:
    ret %dst
.endproc

.proc export @memset (%dst: ptr, %c: i32, %n: i32) : ptr, cc "c", nounwind
entry:
    %cb = trunc.i8 %c
    jmp loop(0)
loop (%i: i32):
    %done = cmp_ge_u.i32 %i, %n
    br %done, exit, body
body:
    %dp = ptr_add.i32 %dst, %i
    store.i8 %cb, %dp, align 1
    %ni = add.i32 %i, 1
    jmp loop(%ni)
exit:
    ret %dst
.endproc

.proc export @memcmp (%a: ptr, %b: ptr, %n: i32) : i32, cc "c", nounwind
entry:
    jmp loop(0)
loop (%i: i32):
    %done = cmp_ge_u.i32 %i, %n
    br %done, eq, body
body:
    %ap = ptr_add.i32 %a, %i
    %bp = ptr_add.i32 %b, %i
    %av = load.i8 %ap, align 1
    %bv = load.i8 %bp, align 1
    %ne = cmp_ne.i8 %av, %bv
    br %ne, diff, next
diff:
    %a32 = zext.i32 %av
    %b32 = zext.i32 %bv
    %d = sub.i32 %a32, %b32
    ret %d
next:
    %ni = add.i32 %i, 1
    jmp loop(%ni)
eq:
    ret 0
.endproc

.proc export @strlen (%s: ptr) : i32, cc "c", nounwind
entry:
    jmp loop(0)
loop (%i: i32):
    %p = ptr_add.i32 %s, %i
    %c = load.i8 %p, align 1
    %z = cmp_eq.i8 %c, 0
    br %z, done, step
step:
    %ni = add.i32 %i, 1
    jmp loop(%ni)
done:
    ret %i
.endproc

.proc export @malloc (%sz: i32) : ptr, cc "c", nounwind
entry:
    %zsz = cmp_eq.i32 %sz, 0
    %sz1 = select.i32 %zsz, 1, %sz
    %too_big = cmp_gt_u.i32 %sz1, 262128
    br %too_big, ret_null, chk_fit
chk_fit:
    %cp = addr @_heap_cur
    %off = load.i32 %cp, align 4
    %a1 = add.i32 %sz1, 15
    %a2 = and.i32 %a1, -16
    %tot = add.i32 %a2, 16
    %nxt = add.i32 %off, %tot
    %oom = cmp_gt_u.i32 %nxt, 262144
    br %oom, ret_null, alloc
ret_null:
    %z = inttoptr.ptr 0
    ret %z
alloc:
    %base = addr @__heap_buf
    %cur = ptr_add.i32 %base, %off
    store.i32 %sz1, %cur, align 4
    store.i32 %nxt, %cp, align 4
    %res = ptr_add.i32 %cur, 16
    ret %res
.endproc

.proc export @calloc (%n: i32, %sz: i32) : ptr, cc "c", nounwind
entry:
    %nz_n = cmp_ne.i32 %n, 0
    br %nz_n, chk_ovf, do_alloc(0)
chk_ovf:
    %max_sz = div_u.i32 262144, %n
    %ovf = cmp_gt_u.i32 %sz, %max_sz
    br %ovf, ret_null, do_mul
ret_null:
    %z = inttoptr.ptr 0
    ret %z
do_mul:
    %prod = mul.i32 %n, %sz
    jmp do_alloc(%prod)
do_alloc (%tot: i32):
    %p = call @malloc(%tot)
    %pi = ptrtoint.i32 %p
    %nz = cmp_ne.i32 %pi, 0
    br %nz, zero, done
zero:
    call @memset(%p, 0, %tot)
    jmp done
done:
    ret %p
.endproc

.proc export @realloc (%p: ptr, %sz: i32) : ptr, cc "c", nounwind
entry:
    %sz0 = cmp_eq.i32 %sz, 0
    br %sz0, ret_null, nonzero
ret_null:
    call @free(%p)
    %nullp = inttoptr.ptr 0
    ret %nullp
nonzero:
    %pi = ptrtoint.i32 %p
    %z = cmp_eq.i32 %pi, 0
    br %z, just_malloc, copy
just_malloc:
    %m = call @malloc(%sz)
    ret %m
copy:
    %hp = ptr_add.i32 %p, -16
    %old_sz = load.i32 %hp, align 4
    %np = call @malloc(%sz)
    %npi = ptrtoint.i32 %np
    %fail = cmp_eq.i32 %npi, 0
    br %fail, done, do_copy
do_copy:
    %lt = cmp_lt_u.i32 %old_sz, %sz
    %cp_n = select.i32 %lt, %old_sz, %sz
    call @memcpy(%np, %p, %cp_n)
    jmp done
done:
    ret %np
.endproc

.proc export @free (%p: ptr) : void, cc "c", nounwind
entry:
    ret
.endproc

.proc export @putchar (%c: i32) : i32, cc "c", nounwind
entry:
    %b = and.i32 %c, 255
    call @_pir_m68k_putc(%b)
    ret %b
.endproc

.proc export @puts (%s: ptr) : i32, cc "c", nounwind
entry:
    jmp loop(0)
loop (%i: i32):
    %p = ptr_add.i32 %s, %i
    %c = load.i8 %p, align 1
    %z = cmp_eq.i8 %c, 0
    br %z, nl, emit
emit:
    %c32 = zext.i32 %c
    call @_pir_m68k_putc(%c32)
    %ni = add.i32 %i, 1
    jmp loop(%ni)
nl:
    call @_pir_m68k_putc(10)
    %tot = add.i32 %i, 1
    ret %tot
.endproc

.proc @_print_str (%s: ptr) : i32, nounwind
entry:
    jmp loop(0)
loop (%i: i32):
    %p = ptr_add.i32 %s, %i
    %c = load.i8 %p, align 1
    %z = cmp_eq.i8 %c, 0
    br %z, done, emit
emit:
    %c32 = zext.i32 %c
    call @_pir_m68k_putc(%c32)
    %ni = add.i32 %i, 1
    jmp loop(%ni)
done:
    ret %i
.endproc

.proc @_print_uint (%v: i64, %base: i64, %upper: i32) : i32, nounwind
entry:
    %z = cmp_eq.i64 %v, 0
    br %z, zero, conv
zero:
    call @_pir_m68k_putc(48)
    ret 1
conv:
    %buf = alloca array(32, i8), align 4
    %qp = alloca i64, align 4
    %rp = alloca i64, align 4
    %is_hi = cmp_ne.i32 %upper, 0
    %hi_p = addr @_hex_hi
    %lo_p = addr @_hex_lo
    %digs = select.ptr %is_hi, %hi_p, %lo_p
    jmp dloop(%v, 0)
dloop (%cur: i64, %n: i32):
    %done = cmp_eq.i64 %cur, 0
    br %done, ploop(%n), dbody
dbody:
    call @_u64_divmod(%cur, %base, %qp, %rp)
    %q = load.i64 %qp, align 4
    %r = load.i64 %rp, align 4
    %ri = trunc.i32 %r
    %dp = ptr_add.i32 %digs, %ri
    %ch = load.i8 %dp, align 1
    %bp = ptr_add.i32 %buf, %n
    store.i8 %ch, %bp, align 1
    %nn = add.i32 %n, 1
    jmp dloop(%q, %nn)
ploop (%k: i32):
    %pdone = cmp_eq.i32 %k, 0
    br %pdone, ret_n(%n), pbody
pbody:
    %k1 = sub.i32 %k, 1
    %bp2 = ptr_add.i32 %buf, %k1
    %ch2 = load.i8 %bp2, align 1
    %ch32 = zext.i32 %ch2
    call @_pir_m68k_putc(%ch32)
    jmp ploop(%k1)
ret_n (%cnt: i32):
    ret %cnt
.endproc

.proc @_print_double (%v0: f64, %prec0: i32) : i32, nounwind
entry:
    %isnan = fcmp_une.f64 %v0, %v0
    br %isnan, p_nan, chk_sign
p_nan:
    %sn = addr @_str_nan
    %nn = call @_print_str(%sn)
    ret %nn
chk_sign:
    %bits = bitcast.i64 %v0
    %sgn = shr.i64 %bits, 63
    %is_neg = cmp_ne.i64 %sgn, 0
    br %is_neg, do_neg, chk_inf(%v0, 0)
do_neg:
    call @_pir_m68k_putc(45)
    %nv = fneg.f64 %v0
    jmp chk_inf(%nv, 1)
chk_inf (%v: f64, %n0: i32):
    %abits = bitcast.i64 %v
    %infb = const.i64 9218868437227405312
    %is_inf = cmp_eq.i64 %abits, %infb
    br %is_inf, p_inf, chk_sci
p_inf:
    %si = addr @_str_inf
    %ni = call @_print_str(%si)
    %ti = add.i32 %n0, %ni
    ret %ti
chk_sci:
    %k1e18 = const.f64 1e18
    %big = fcmp_oge.f64 %v, %k1e18
    br %big, sci16(%v, 0), do_num(%v, -1)
sci16 (%vs16: f64, %se16: i32):
    %k1e16 = const.f64 1e16
    %g16 = fcmp_oge.f64 %vs16, %k1e16
    br %g16, sci16_s, sci8(%vs16, %se16)
sci16_s:
    %vs16n = fdiv.f64 %vs16, %k1e16
    %se16n = add.i32 %se16, 16
    jmp sci16(%vs16n, %se16n)
sci8 (%vs8: f64, %se8: i32):
    %k1e8 = const.f64 1e8
    %g8 = fcmp_oge.f64 %vs8, %k1e8
    br %g8, sci8_s, sci1(%vs8, %se8)
sci8_s:
    %vs8n = fdiv.f64 %vs8, %k1e8
    %se8n = add.i32 %se8, 8
    jmp sci8(%vs8n, %se8n)
sci1 (%vs1: f64, %se1: i32):
    %k10 = const.f64 10.0
    %g1 = fcmp_oge.f64 %vs1, %k10
    br %g1, sci1_s, do_num(%vs1, %se1)
sci1_s:
    %vs1n = fdiv.f64 %vs1, %k10
    %se1n = add.i32 %se1, 1
    jmp sci1(%vs1n, %se1n)
do_num (%vn: f64, %sci_e0: i32):
    %p_neg = cmp_lt_s.i32 %prec0, 0
    %p1 = select.i32 %p_neg, 6, %prec0
    %p_hi = cmp_gt_s.i32 %p1, 9
    %prec = select.i32 %p_hi, 9, %p1
    jmp sloop(0, 1)
sloop (%si2: i32, %sc: i32):
    %sdone = cmp_ge_s.i32 %si2, %prec
    br %sdone, fmt(%sc), sbody
sbody:
    %sc2 = mul.i32 %sc, 10
    %si3 = add.i32 %si2, 1
    jmp sloop(%si3, %sc2)
fmt (%iscale: i32):
    %ipart0 = fptoui.i64 %vn
    %ip_f = uitofp.f64 %ipart0
    %frac0 = fsub.f64 %vn, %ip_f
    %zf = const.f64 0.0
    %fneg = fcmp_olt.f64 %frac0, %zf
    %frac = select.f64 %fneg, %zf, %frac0
    %sc_f = uitofp.f64 %iscale
    %fs = fmul.f64 %frac, %sc_f
    %half = const.f64 0.5
    %fs2 = fadd.f64 %fs, %half
    %fpart0 = fptoui.i32 %fs2
    %ovf = cmp_ge_u.i32 %fpart0, %iscale
    %fpart_ov = sub.i32 %fpart0, %iscale
    %ipart_ov = add.i64 %ipart0, 1
    %fpart1 = select.i32 %ovf, %fpart_ov, %fpart0
    %ipart1 = select.i64 %ovf, %ipart_ov, %ipart0
    %is_sci = cmp_ge_s.i32 %sci_e0, 0
    %ip_ge10 = cmp_ge_u.i64 %ipart1, 10
    %sci_ov = and.i8 %is_sci, %ip_ge10
    %one64 = const.i64 1
    %ipart = select.i64 %sci_ov, %one64, %ipart1
    %fpart = select.i32 %sci_ov, 0, %fpart1
    %sci_e1 = add.i32 %sci_e0, 1
    %sci_e = select.i32 %sci_ov, %sci_e1, %sci_e0
    %n1 = call @_print_uint(%ipart, 10, 0)
    %tot1 = add.i32 %n0, %n1
    %has_p = cmp_gt_s.i32 %prec, 0
    br %has_p, do_frac, chk_exp(%tot1)
do_frac:
    call @_pir_m68k_putc(46)
    %tot2 = add.i32 %tot1, 1
    %fbuf = alloca array(16, i8), align 4
    %pm1 = sub.i32 %prec, 1
    jmp floop(%pm1, %fpart)
floop (%fi: i32, %fpv: i32):
    %fdone = cmp_lt_s.i32 %fi, 0
    br %fdone, fprint(0), fbody
fbody:
    %dig = rem_u.i32 %fpv, 10
    %fpn = div_u.i32 %fpv, 10
    %ch = add.i32 %dig, 48
    %ch8 = trunc.i8 %ch
    %bp = ptr_add.i32 %fbuf, %fi
    store.i8 %ch8, %bp, align 1
    %fi2 = sub.i32 %fi, 1
    jmp floop(%fi2, %fpn)
fprint (%pi: i32):
    %pdone = cmp_ge_s.i32 %pi, %prec
    br %pdone, frac_end, fpbody
fpbody:
    %bp2 = ptr_add.i32 %fbuf, %pi
    %c8 = load.i8 %bp2, align 1
    %c32 = zext.i32 %c8
    call @_pir_m68k_putc(%c32)
    %pi2 = add.i32 %pi, 1
    jmp fprint(%pi2)
frac_end:
    %tot3 = add.i32 %tot2, %prec
    jmp chk_exp(%tot3)
chk_exp (%tot_e: i32):
    br %is_sci, emit_exp, done(%tot_e)
emit_exp:
    call @_pir_m68k_putc(101)
    call @_pir_m68k_putc(43)
    %te2 = add.i32 %tot_e, 2
    %lt10 = cmp_lt_s.i32 %sci_e, 10
    br %lt10, exp_pad0, exp_num(%te2)
exp_pad0:
    call @_pir_m68k_putc(48)
    %te3 = add.i32 %te2, 1
    jmp exp_num(%te3)
exp_num (%te4: i32):
    %se64 = zext.i64 %sci_e
    %ne = call @_print_uint(%se64, 10, 0)
    %te5 = add.i32 %te4, %ne
    jmp done(%te5)
done (%res: i32):
    ret %res
.endproc

.proc export @printf (%fmt: ptr, ...) : i32, cc "c", nounwind
entry:
    %ap = alloca va_list
    va_start %ap
    jmp loop(%fmt, 0)
loop (%s: ptr, %tot: i32):
    %c = load.i8 %s, align 1
    %z = cmp_eq.i8 %c, 0
    br %z, finish(%tot), check_pct
check_pct:
    %is_pct = cmp_eq.i8 %c, 37
    br %is_pct, spec_start, plain
plain:
    %c32 = zext.i32 %c
    call @_pir_m68k_putc(%c32)
    %s1 = ptr_add.i32 %s, 1
    %t1 = add.i32 %tot, 1
    jmp loop(%s1, %t1)
spec_start:
    %s2 = ptr_add.i32 %s, 1
    %c2 = load.i8 %s2, align 1
    %is_p2 = cmp_eq.i8 %c2, 37
    br %is_p2, emit_pct, skip_flags(%s2)
emit_pct:
    call @_pir_m68k_putc(37)
    %s3 = ptr_add.i32 %s2, 1
    %t2 = add.i32 %tot, 1
    jmp loop(%s3, %t2)
skip_flags (%sf: ptr):
    %cf = load.i8 %sf, align 1
    %f1 = cmp_eq.i8 %cf, 45
    %f2 = cmp_eq.i8 %cf, 43
    %f3 = cmp_eq.i8 %cf, 32
    %f4 = cmp_eq.i8 %cf, 48
    %f5 = cmp_eq.i8 %cf, 35
    %fa = or.i8 %f1, %f2
    %fb = or.i8 %f3, %f4
    %fc = or.i8 %fa, %fb
    %is_fl = or.i8 %fc, %f5
    br %is_fl, sf_next, skip_width(%sf)
sf_next:
    %sf2 = ptr_add.i32 %sf, 1
    jmp skip_flags(%sf2)
skip_width (%sw: ptr):
    %cw = load.i8 %sw, align 1
    %ge0 = cmp_ge_u.i8 %cw, 48
    %le9 = cmp_le_u.i8 %cw, 57
    %isd = and.i8 %ge0, %le9
    br %isd, sw_next, check_dot(%sw)
sw_next:
    %sw2 = ptr_add.i32 %sw, 1
    jmp skip_width(%sw2)
check_dot (%sd: ptr):
    %cd = load.i8 %sd, align 1
    %is_dot = cmp_eq.i8 %cd, 46
    br %is_dot, dot_start, check_len(%sd, -1)
dot_start:
    %sd1 = ptr_add.i32 %sd, 1
    jmp prec_loop(%sd1, 0)
prec_loop (%sp: ptr, %pr: i32):
    %cp = load.i8 %sp, align 1
    %pge = cmp_ge_u.i8 %cp, 48
    %ple = cmp_le_u.i8 %cp, 57
    %pisd = and.i8 %pge, %ple
    br %pisd, prec_step, check_len(%sp, %pr)
prec_step:
    %pr10 = mul.i32 %pr, 10
    %cp32 = zext.i32 %cp
    %dv = sub.i32 %cp32, 48
    %prn = add.i32 %pr10, %dv
    %sp2 = ptr_add.i32 %sp, 1
    jmp prec_loop(%sp2, %prn)
check_len (%sl: ptr, %prec_l: i32):
    %cl = load.i8 %sl, align 1
    %is_l = cmp_eq.i8 %cl, 108
    br %is_l, len_l1, dispatch(%sl, %prec_l, 0)
len_l1:
    %sl1 = ptr_add.i32 %sl, 1
    %cl1 = load.i8 %sl1, align 1
    %is_ll1 = cmp_eq.i8 %cl1, 108
    br %is_ll1, len_l2, dispatch(%sl1, %prec_l, 0)
len_l2:
    %sl2 = ptr_add.i32 %sl1, 1
    jmp dispatch(%sl2, %prec_l, 1)
dispatch (%sc: ptr, %prec: i32, %is_ll: i32):
    %cc = load.i8 %sc, align 1
    %snext = ptr_add.i32 %sc, 1
    %cc32 = zext.i32 %cc
    switch.i32 %cc32, loop(%snext, %tot)
        .case 100, fmt_d
        .case 105, fmt_d
        .case 117, fmt_u
        .case 120, fmt_x
        .case 88, fmt_X
        .case 102, fmt_f
        .case 70, fmt_f
        .case 99, fmt_c
        .case 115, fmt_s
    .endswitch
fmt_d:
    %ll_b = cmp_ne.i32 %is_ll, 0
    br %ll_b, d_64, d_32
d_64:
    %v64 = va_arg.i64 %ap
    jmp d_emit(%v64)
d_32:
    %v32 = va_arg.i32 %ap
    %vs64 = sext.i64 %v32
    jmp d_emit(%vs64)
d_emit (%dv2: i64):
    %neg = cmp_lt_s.i64 %dv2, 0
    br %neg, d_neg, d_pos
d_neg:
    call @_pir_m68k_putc(45)
    %z64 = const.i64 0
    %ab = sub.i64 %z64, %dv2
    %nd = call @_print_uint(%ab, 10, 0)
    %nt1 = add.i32 %tot, 1
    %nt2 = add.i32 %nt1, %nd
    jmp loop(%snext, %nt2)
d_pos:
    %np = call @_print_uint(%dv2, 10, 0)
    %ntp = add.i32 %tot, %np
    jmp loop(%snext, %ntp)
fmt_u:
    %ull_b = cmp_ne.i32 %is_ll, 0
    br %ull_b, u_64, u_32
u_64:
    %uv64 = va_arg.i64 %ap
    jmp u_emit(%uv64)
u_32:
    %uv32 = va_arg.i32 %ap
    %uz64 = zext.i64 %uv32
    jmp u_emit(%uz64)
u_emit (%uv: i64):
    %nu = call @_print_uint(%uv, 10, 0)
    %ntu = add.i32 %tot, %nu
    jmp loop(%snext, %ntu)
fmt_x:
    %xll_b = cmp_ne.i32 %is_ll, 0
    br %xll_b, x_64, x_32
x_64:
    %xv64 = va_arg.i64 %ap
    jmp x_emit(%xv64, 0)
x_32:
    %xv32 = va_arg.i32 %ap
    %xz64 = zext.i64 %xv32
    jmp x_emit(%xz64, 0)
fmt_X:
    %Xll_b = cmp_ne.i32 %is_ll, 0
    br %Xll_b, X_64, X_32
X_64:
    %Xv64 = va_arg.i64 %ap
    jmp x_emit(%Xv64, 1)
X_32:
    %Xv32 = va_arg.i32 %ap
    %Xz64 = zext.i64 %Xv32
    jmp x_emit(%Xz64, 1)
x_emit (%xv: i64, %up: i32):
    %nx = call @_print_uint(%xv, 16, %up)
    %ntx = add.i32 %tot, %nx
    jmp loop(%snext, %ntx)
fmt_f:
    %fv = va_arg.f64 %ap
    %nf = call @_print_double(%fv, %prec)
    %ntf = add.i32 %tot, %nf
    jmp loop(%snext, %ntf)
fmt_c:
    %cv = va_arg.i32 %ap
    %cb = and.i32 %cv, 255
    call @_pir_m68k_putc(%cb)
    %ntc = add.i32 %tot, 1
    jmp loop(%snext, %ntc)
fmt_s:
    %sv = va_arg.ptr %ap
    %svi = ptrtoint.i32 %sv
    %sn = cmp_eq.i32 %svi, 0
    %np0 = addr @_str_null
    %str = select.ptr %sn, %np0, %sv
    %ns = call @_print_str(%str)
    %nts = add.i32 %tot, %ns
    jmp loop(%snext, %nts)
finish (%final: i32):
    va_end %ap
    ret %final
.endproc

.proc export @exit (%code: i32) : void, cc "c", noreturn
entry:
    %c = and.i32 %code, 255
    call @_pir_m68k_exit(%c)
    trap
.endproc

.proc export @abort () : void, cc "c", noreturn
entry:
    call @_pir_m68k_exit(132)
    trap
.endproc

.proc export @fma (%a: f64, %b: f64, %c: f64) : f64, cc "c", nounwind
entry:
    %p = fmul.f64 %a, %b
    %r = fadd.f64 %p, %c
    ret %r
.endproc

.proc export @fmaf (%a: f32, %b: f32, %c: f32) : f32, cc "c", nounwind
entry:
    %ad = fpext.f64 %a
    %bd = fpext.f64 %b
    %cd = fpext.f64 %c
    %p = fmul.f64 %ad, %bd
    %s = fadd.f64 %p, %cd
    %r = fptrunc.f32 %s
    ret %r
.endproc

.proc export @sqrt (%x: f64) : f64, cc "c", nounwind
entry:
    %is_nan = fcmp_une.f64 %x, %x
    br %is_nan, ret_x, chk_zero
chk_zero:
    %z0 = const.f64 0.0
    %eq0 = fcmp_oeq.f64 %x, %z0
    br %eq0, ret_x, chk_neg
chk_neg:
    %lt0 = fcmp_olt.f64 %x, %z0
    br %lt0, ret_nan, chk_inf
chk_inf:
    %bits = bitcast.i64 %x
    %infb = const.i64 9218868437227405312
    %is_inf = cmp_eq.i64 %bits, %infb
    br %is_inf, ret_x, chk_sub
ret_nan:
    %nanv = const.f64 nan
    ret %nanv
ret_x:
    ret %x
chk_sub:
    %eb = shr.i64 %bits, 52
    %is_sub = cmp_eq.i64 %eb, 0
    br %is_sub, scale_sub, newton_init(%x, %bits)
scale_sub:
    %up54 = const.f64 0x1p+54
    %xs = fmul.f64 %x, %up54
    %bs = bitcast.i64 %xs
    jmp newton_init(%xs, %bs)
newton_init (%xw: f64, %bw: i64):
    %h0 = shr.i64 %bw, 1
    %bias = const.i64 2303591209400008704
    %g0b = add.i64 %h0, %bias
    %g0 = bitcast.f64 %g0b
    jmp nloop(0, %g0)
nloop (%i: i32, %g: f64):
    %done = cmp_ge_s.i32 %i, 8
    br %done, ndone, nstep
nstep:
    %q = fdiv.f64 %xw, %g
    %s = fadd.f64 %g, %q
    %hf = const.f64 0.5
    %gn = fmul.f64 %s, %hf
    %ni = add.i32 %i, 1
    jmp nloop(%ni, %gn)
ndone:
    br %is_sub, unscale_sub, ret_g
unscale_sub:
    %dn27 = const.f64 0x1p-27
    %gr = fmul.f64 %g, %dn27
    ret %gr
ret_g:
    ret %g
.endproc

.proc export @sqrtf (%x: f32) : f32, cc "c", nounwind
entry:
    %d = fpext.f64 %x
    %s = call @sqrt(%d)
    %r = fptrunc.f32 %s
    ret %r
.endproc

.proc export @trunc (%x: f64) : f64, cc "c", nounwind
entry:
    %b = bitcast.i64 %x
    %e0 = shr.i64 %b, 52
    %exp = and.i64 %e0, 2047
    %e_i = trunc.i32 %exp
    %unb = sub.i32 %e_i, 1023
    %lt0 = cmp_lt_s.i32 %unb, 0
    br %lt0, ret_sz, chk_big
ret_sz:
    %smask = const.i64 9223372036854775808
    %sb = and.i64 %b, %smask
    %sz = bitcast.f64 %sb
    ret %sz
chk_big:
    %ge52 = cmp_ge_s.i32 %unb, 52
    br %ge52, ret_x, mask_frac
ret_x:
    ret %x
mask_frac:
    %fb = sub.i32 52, %unb
    %fb6 = zext.i64 %fb
    %one = const.i64 1
    %sh = shl.i64 %one, %fb6
    %fm = sub.i64 %sh, 1
    %all = const.i64 -1
    %km = xor.i64 %fm, %all
    %rb = and.i64 %b, %km
    %rf = bitcast.f64 %rb
    ret %rf
.endproc

.proc export @floor (%x: f64) : f64, cc "c", nounwind
entry:
    %t = call @trunc(%x)
    %lt = fcmp_olt.f64 %x, %t
    br %lt, sub1, done
sub1:
    %one = const.f64 1.0
    %r = fsub.f64 %t, %one
    ret %r
done:
    ret %t
.endproc

.proc export @ceil (%x: f64) : f64, cc "c", nounwind
entry:
    %t = call @trunc(%x)
    %gt = fcmp_ogt.f64 %x, %t
    br %gt, add1, done
add1:
    %one = const.f64 1.0
    %r = fadd.f64 %t, %one
    ret %r
done:
    ret %t
.endproc

.proc export @round (%x: f64) : f64, cc "c", nounwind
entry:
    %u = bitcast.i64 %x
    %es = shr.i64 %u, 52
    %em = and.i64 %es, 2047
    %e32 = trunc.i32 %em
    %exp = sub.i32 %e32, 1023
    %sm = const.i64 -9223372036854775808
    %sbit = and.i64 %u, %sm
    %ge52 = cmp_ge_s.i32 %exp, 52
    br %ge52, ret_x, chk_m1
ret_x:
    ret %x
chk_m1:
    %ltm1 = cmp_lt_s.i32 %exp, -1
    br %ltm1, ret_sz, chk_eqm1
ret_sz:
    %sf = bitcast.f64 %sbit
    ret %sf
chk_eqm1:
    %eqm1 = cmp_eq.i32 %exp, -1
    br %eqm1, ret_s1, normal
ret_s1:
    %p1 = const.i64 4607182418800017408
    %s1 = or.i64 %sbit, %p1
    %s1f = bitcast.f64 %s1
    ret %s1f
normal:
    %sh = sub.i32 52, %exp
    %sh64 = zext.i64 %sh
    %one = const.i64 1
    %unit = shl.i64 %one, %sh64
    %half = shr.i64 %unit, 1
    %m = sub.i64 %unit, 1
    %all1 = const.i64 -1
    %nm = xor.i64 %m, %all1
    %t = and.i64 %u, %nm
    %fr = and.i64 %u, %m
    %up = cmp_ge_u.i64 %fr, %half
    %tu = add.i64 %t, %unit
    %ru = select.i64 %up, %tu, %t
    %rf = bitcast.f64 %ru
    ret %rf
.endproc

.proc export @truncf (%x: f32) : f32, cc "c", nounwind
entry:
    %d = fpext.f64 %x
    %t = call @trunc(%d)
    %r = fptrunc.f32 %t
    ret %r
.endproc

.proc export @floorf (%x: f32) : f32, cc "c", nounwind
entry:
    %d = fpext.f64 %x
    %t = call @floor(%d)
    %r = fptrunc.f32 %t
    ret %r
.endproc

.proc export @ceilf (%x: f32) : f32, cc "c", nounwind
entry:
    %d = fpext.f64 %x
    %t = call @ceil(%d)
    %r = fptrunc.f32 %t
    ret %r
.endproc

.proc export @roundf (%x: f32) : f32, cc "c", nounwind
entry:
    %d = fpext.f64 %x
    %t = call @round(%d)
    %r = fptrunc.f32 %t
    ret %r
.endproc

.proc export @__pir_atomic_load_16 (%p: ptr, %out: ptr, %ord: i32) : void, cc "c", nounwind
entry:
    call @memcpy(%out, %p, 16)
    ret
.endproc

.proc export @__pir_atomic_store_16 (%p: ptr, %val: ptr, %ord: i32) : void, cc "c", nounwind
entry:
    call @memcpy(%p, %val, 16)
    ret
.endproc

.proc export @__pir_atomic_rmw_16 (%op: i32, %p: ptr, %val: ptr, %out: ptr, %ord: i32) : void, cc "c", nounwind
entry:
    %o0 = load.i64 %p, align 4
    %p8 = ptr_add.i32 %p, 8
    %o1 = load.i64 %p8, align 4
    %v0 = load.i64 %val, align 4
    %val8 = ptr_add.i32 %val, 8
    %v1 = load.i64 %val8, align 4
    store.i64 %o0, %out, align 4
    %out8 = ptr_add.i32 %out, 8
    store.i64 %o1, %out8, align 4
    switch.i32 %op, done(%o0, %o1)
        .case 0, op_add
        .case 1, op_sub
        .case 2, op_and
        .case 3, op_or
        .case 4, op_xor
        .case 5, op_xchg
    .endswitch
op_add:
    %a1 = add.i64 %o1, %v1
    %c1 = cmp_lt_u.i64 %a1, %o1
    %c64 = zext.i64 %c1
    %a0a = add.i64 %o0, %v0
    %a0 = add.i64 %a0a, %c64
    jmp done(%a0, %a1)
op_sub:
    %s1 = sub.i64 %o1, %v1
    %b1 = cmp_lt_u.i64 %o1, %v1
    %b64 = zext.i64 %b1
    %s0a = sub.i64 %o0, %v0
    %s0 = sub.i64 %s0a, %b64
    jmp done(%s0, %s1)
op_and:
    %n0 = and.i64 %o0, %v0
    %n1 = and.i64 %o1, %v1
    jmp done(%n0, %n1)
op_or:
    %r0 = or.i64 %o0, %v0
    %r1 = or.i64 %o1, %v1
    jmp done(%r0, %r1)
op_xor:
    %x0 = xor.i64 %o0, %v0
    %x1 = xor.i64 %o1, %v1
    jmp done(%x0, %x1)
op_xchg:
    jmp done(%v0, %v1)
done (%w0: i64, %w1: i64):
    store.i64 %w0, %p, align 4
    store.i64 %w1, %p8, align 4
    ret
.endproc

.proc export @__pir_atomic_cmpxchg_16 (%p: ptr, %exp: ptr, %des: ptr, %out: ptr, %so: i32, %fo: i32) : i8, cc "c", nounwind
entry:
    call @memcpy(%out, %p, 16)
    %c = call @memcmp(%p, %exp, 16)
    %eq = cmp_eq.i32 %c, 0
    br %eq, do_store, fail
do_store:
    call @memcpy(%p, %des, 16)
    ret 1
fail:
    ret 0
.endproc
