; Copyright (c) 2026 Ummon Karpe
; SPDX-License-Identifier: MIT
;
; Freestanding PIR runtime library shared by Microchip PIC18 (pic18-unknown-elf)
; and Microchip PIC16 Enhanced Mid-Range (pic16-unknown-elf), compiled directly
; by pirc itself!

.target "pic18-unknown-elf"

.tls weak @__pir_exc_head, ptr, align 2
    .ptr null
.enddata
.data @__heap_buf, array(4096, i8), align 2
    .zero
.enddata
.data @_heap_cur, i16, align 2
    .i16 0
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

.proc extern @_pir_pic_putc (%ch: i16) : void, cc "c", nounwind

.proc extern @_pir_pic_exit (%code: i16) : void, cc "c", noreturn

.proc extern @__pir_longjmp (%jb: ptr, %val: i16) : void, cc "c", noreturn

.proc @_u64_divmod (%a: i64, %b: i64, %q_out: ptr, %r_out: ptr) : void, nounwind
entry:
    jmp loop(63, 0, 0)
loop (%bit: i16, %q: i64, %r: i64):
    %done = cmp_lt_s.i16 %bit, 0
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
    %nb = sub.i16 %bit, 1
    jmp loop(%nb, %qn, %rn)
finish:
    store.i64 %q, %q_out, align 2
    store.i64 %r, %r_out, align 2
    ret
.endproc

.proc export @__udivdi3 (%a: i64, %b: i64) : i64, cc "c", nounwind
entry:
    %qp = alloca i64, align 2
    %rp = alloca i64, align 2
    call @_u64_divmod(%a, %b, %qp, %rp)
    %q = load.i64 %qp, align 2
    ret %q
.endproc

.proc export @__umoddi3 (%a: i64, %b: i64) : i64, cc "c", nounwind
entry:
    %qp = alloca i64, align 2
    %rp = alloca i64, align 2
    call @_u64_divmod(%a, %b, %qp, %rp)
    %r = load.i64 %rp, align 2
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
    %qp = alloca i64, align 2
    %rp = alloca i64, align 2
    call @_u64_divmod(%ua, %ub, %qp, %rp)
    %q = load.i64 %qp, align 2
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
    %qp = alloca i64, align 2
    %rp = alloca i64, align 2
    call @_u64_divmod(%ua, %ub, %qp, %rp)
    %r = load.i64 %rp, align 2
    %nr = sub.i64 %z0, %r
    %res = select.i64 %na, %nr, %r
    ret %res
.endproc

.proc @_u128_divmod (%out: ptr, %alo: i64, %ahi: i64, %blo: i64, %bhi: i64, %is_s: i16, %want_r: i16) : void, nounwind
entry:
    %z0 = const.i64 0
    %sa = cmp_lt_s.i64 %ahi, 0
    %sb = cmp_lt_s.i64 %bhi, 0
    %is_s_b = cmp_ne.i16 %is_s, 0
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
loop (%bit: i16, %qlo: i64, %qhi: i64, %rlo: i64, %rhi: i64):
    %done = cmp_lt_s.i16 %bit, 0
    br %done, finish(%qlo, %qhi, %rlo, %rhi), body
body:
    %rhi1 = shl.i64 %rhi, 1
    %rlo_top = shr.i64 %rlo, 63
    %rhi2 = or.i64 %rhi1, %rlo_top
    %rlo1 = shl.i64 %rlo, 1
    %ge64 = cmp_ge_s.i16 %bit, 64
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
    %nb_i = sub.i16 %bit, 1
    jmp loop(%nb_i, %qlo_s, %qhi_s, %rlo_s, %rhi_s)
finish (%fqlo: i64, %fqhi: i64, %frlo: i64, %frhi: i64):
    %wr_b = cmp_ne.i16 %want_r, 0
    %res_lo0 = select.i64 %wr_b, %frlo, %fqlo
    %res_hi0 = select.i64 %wr_b, %frhi, %fqhi
    %qneg = xor.i8 %na, %nb
    %rneg = select.i8 %wr_b, %na, %qneg
    %nlo = sub.i64 %z0, %res_lo0
    %cy = cmp_ne.i64 %res_lo0, 0
    %cy64 = zext.i64 %cy
    %nhi0 = sub.i64 %z0, %res_hi0
    %nhi = sub.i64 %nhi0, %cy64
    %outlo = select.i64 %rneg, %nlo, %res_lo0
    %outhi = select.i64 %rneg, %nhi, %res_hi0
    store.i64 %outlo, %out, align 2
    %p8 = ptr_add.i16 %out, 8
    store.i64 %outhi, %p8, align 2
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

.proc export @__pir_atomic_load_4 (%p: ptr, %out: ptr) : void, cc "c", nounwind
entry:
    %v = load.i32 %p, align 2
    store.i32 %v, %out, align 2
    ret
.endproc

.proc export @__pir_atomic_store_4 (%p: ptr, %lo: i16, %hi: i16) : void, cc "c", nounwind
entry:
    store.i16 %lo, %p, align 2
    %p2 = ptr_add.i16 %p, 2
    store.i16 %hi, %p2, align 2
    ret
.endproc

.proc export @__pir_atomic_rmw_4 (%p: ptr, %out: ptr, %op: i16, %lo: i16, %hi: i16) : void, cc "c", nounwind
entry:
    %old = load.i32 %p, align 2
    %lo32 = zext.i32 %lo
    %hi32 = zext.i32 %hi
    %hi_s = shl.i32 %hi32, 16
    %rhs = or.i32 %hi_s, %lo32
    switch.i16 %op, do_xchg
        .case 0, do_add
        .case 1, do_sub
        .case 2, do_and
        .case 3, do_or
        .case 4, do_xor
        .case 5, do_xchg
    .endswitch
do_add:
    %v0 = add.i32 %old, %rhs
    jmp done(%v0)
do_sub:
    %v1 = sub.i32 %old, %rhs
    jmp done(%v1)
do_and:
    %v2 = and.i32 %old, %rhs
    jmp done(%v2)
do_or:
    %v3 = or.i32 %old, %rhs
    jmp done(%v3)
do_xor:
    %v4 = xor.i32 %old, %rhs
    jmp done(%v4)
do_xchg:
    jmp done(%rhs)
done (%nv: i32):
    store.i32 %old, %out, align 2
    store.i32 %nv, %p, align 2
    ret
.endproc

.proc export @__pir_atomic_cmpxchg_4 (%p: ptr, %out: ptr, %elo: i16, %ehi: i16, %nlo: i16, %nhi: i16) : i8, cc "c", nounwind
entry:
    %old = load.i32 %p, align 2
    %e0 = zext.i32 %elo
    %e1 = zext.i32 %ehi
    %e2 = shl.i32 %e1, 16
    %exp = or.i32 %e2, %e0
    %n0 = zext.i32 %nlo
    %n1 = zext.i32 %nhi
    %n2 = shl.i32 %n1, 16
    %des = or.i32 %n2, %n0
    store.i32 %old, %out, align 2
    %eq = cmp_eq.i32 %old, %exp
    br %eq, hit, miss
hit:
    store.i32 %des, %p, align 2
    ret 1
miss:
    ret 0
.endproc

.proc export @__pir_atomic_load_8 (%p: ptr, %out: ptr) : void, cc "c", nounwind
entry:
    %v = load.i64 %p, align 2
    store.i64 %v, %out, align 2
    ret
.endproc

.proc export @__pir_atomic_store_8 (%p: ptr, %lo: i32, %hi: i32) : void, cc "c", nounwind
entry:
    store.i32 %lo, %p, align 2
    %p4 = ptr_add.i16 %p, 4
    store.i32 %hi, %p4, align 2
    ret
.endproc

.proc export @__pir_atomic_rmw_8 (%p: ptr, %out: ptr, %op: i32, %lo: i32, %hi: i32) : void, cc "c", nounwind
entry:
    %old = load.i64 %p, align 2
    %lo64 = zext.i64 %lo
    %hi64 = zext.i64 %hi
    %hi_s = shl.i64 %hi64, 32
    %rhs = or.i64 %hi_s, %lo64
    %op16 = trunc.i16 %op
    switch.i16 %op16, do_xchg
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
    store.i64 %old, %out, align 2
    store.i64 %nv, %p, align 2
    ret
.endproc

.proc export @__pir_atomic_cmpxchg_8 (%p: ptr, %out: ptr, %elo: i32, %ehi: i32, %nlo: i32, %nhi: i32) : i8, cc "c", nounwind
entry:
    %old = load.i64 %p, align 2
    %e0 = zext.i64 %elo
    %e1 = zext.i64 %ehi
    %e2 = shl.i64 %e1, 32
    %exp = or.i64 %e2, %e0
    %n0 = zext.i64 %nlo
    %n1 = zext.i64 %nhi
    %n2 = shl.i64 %n1, 32
    %des = or.i64 %n2, %n0
    store.i64 %old, %out, align 2
    %eq = cmp_eq.i64 %old, %exp
    br %eq, hit, miss
hit:
    store.i64 %des, %p, align 2
    ret 1
miss:
    ret 0
.endproc

.proc export @__pir_unwind_resume (%exn: ptr) : void, cc "c", noreturn
entry:
    %hp = addr @__pir_exc_head
    %f = load.ptr %hp, align 2
    %fi = ptrtoint.i16 %f
    %is_null = cmp_eq.i16 %fi, 0
    br %is_null, die, resume
die:
    call @_pir_pic_exit(132)
    trap
resume:
    %prev = load.ptr %f, align 2
    store.ptr %prev, %hp, align 2
    %exn_slot = ptr_add.i16 %f, 2
    store.ptr %exn, %exn_slot, align 2
    %jb = ptr_add.i16 %f, 4
    call @__pir_longjmp(%jb, 1)
    trap
.endproc

.proc export @memcpy (%dst: ptr, %src: ptr, %n: i16) : ptr, cc "c", nounwind
entry:
    jmp loop(0)
loop (%i: i16):
    %done = cmp_ge_u.i16 %i, %n
    br %done, exit, body
body:
    %sp = ptr_add.i16 %src, %i
    %dp = ptr_add.i16 %dst, %i
    %b = load.i8 %sp, align 1
    store.i8 %b, %dp, align 1
    %ni = add.i16 %i, 1
    jmp loop(%ni)
exit:
    ret %dst
.endproc

.proc export @memmove (%dst: ptr, %src: ptr, %n: i16) : ptr, cc "c", nounwind
entry:
    %di = ptrtoint.i16 %dst
    %si = ptrtoint.i16 %src
    %fwd = cmp_le_u.i16 %di, %si
    br %fwd, floop(0), bloop(%n)
floop (%i: i16):
    %fdone = cmp_ge_u.i16 %i, %n
    br %fdone, exit, fbody
fbody:
    %sp = ptr_add.i16 %src, %i
    %dp = ptr_add.i16 %dst, %i
    %b = load.i8 %sp, align 1
    store.i8 %b, %dp, align 1
    %ni = add.i16 %i, 1
    jmp floop(%ni)
bloop (%j: i16):
    %bdone = cmp_eq.i16 %j, 0
    br %bdone, exit, bbody
bbody:
    %k = sub.i16 %j, 1
    %sp2 = ptr_add.i16 %src, %k
    %dp2 = ptr_add.i16 %dst, %k
    %b2 = load.i8 %sp2, align 1
    store.i8 %b2, %dp2, align 1
    jmp bloop(%k)
exit:
    ret %dst
.endproc

.proc export @memset (%dst: ptr, %c: i16, %n: i16) : ptr, cc "c", nounwind
entry:
    %cb = trunc.i8 %c
    jmp loop(0)
loop (%i: i16):
    %done = cmp_ge_u.i16 %i, %n
    br %done, exit, body
body:
    %dp = ptr_add.i16 %dst, %i
    store.i8 %cb, %dp, align 1
    %ni = add.i16 %i, 1
    jmp loop(%ni)
exit:
    ret %dst
.endproc

.proc export @memcmp (%a: ptr, %b: ptr, %n: i16) : i32, cc "c", nounwind
entry:
    jmp loop(0)
loop (%i: i16):
    %done = cmp_ge_u.i16 %i, %n
    br %done, eq, body
body:
    %ap = ptr_add.i16 %a, %i
    %bp = ptr_add.i16 %b, %i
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
    %ni = add.i16 %i, 1
    jmp loop(%ni)
eq:
    ret 0
.endproc

.proc export @strlen (%s: ptr) : i16, cc "c", nounwind
entry:
    jmp loop(0)
loop (%i: i16):
    %p = ptr_add.i16 %s, %i
    %c = load.i8 %p, align 1
    %z = cmp_eq.i8 %c, 0
    br %z, done, step
step:
    %ni = add.i16 %i, 1
    jmp loop(%ni)
done:
    ret %i
.endproc

.proc export @malloc (%sz: i16) : ptr, cc "c", nounwind
entry:
    %zsz = cmp_eq.i16 %sz, 0
    %sz1 = select.i16 %zsz, 1, %sz
    %too_big = cmp_gt_u.i16 %sz1, 4092
    br %too_big, ret_null, chk_fit
chk_fit:
    %cp = addr @_heap_cur
    %off = load.i16 %cp, align 2
    %a1 = add.i16 %sz1, 3
    %a2 = and.i16 %a1, -4
    %tot = add.i16 %a2, 4
    %nxt = add.i16 %off, %tot
    %oom = cmp_gt_u.i16 %nxt, 4096
    br %oom, ret_null, alloc
ret_null:
    %z = inttoptr.ptr 0
    ret %z
alloc:
    %base = addr @__heap_buf
    %cur = ptr_add.i16 %base, %off
    store.i16 %sz1, %cur, align 2
    store.i16 %nxt, %cp, align 2
    %res = ptr_add.i16 %cur, 4
    ret %res
.endproc

.proc export @calloc (%n: i16, %sz: i16) : ptr, cc "c", nounwind
entry:
    %nz_n = cmp_ne.i16 %n, 0
    br %nz_n, chk_ovf, do_alloc(0)
chk_ovf:
    %max_sz = div_u.i16 4096, %n
    %ovf = cmp_gt_u.i16 %sz, %max_sz
    br %ovf, ret_null, do_mul
ret_null:
    %z = inttoptr.ptr 0
    ret %z
do_mul:
    %prod = mul.i16 %n, %sz
    jmp do_alloc(%prod)
do_alloc (%tot: i16):
    %p = call @malloc(%tot)
    %pi = ptrtoint.i16 %p
    %nz = cmp_ne.i16 %pi, 0
    br %nz, zero, done
zero:
    call @memset(%p, 0, %tot)
    jmp done
done:
    ret %p
.endproc

.proc export @realloc (%p: ptr, %sz: i16) : ptr, cc "c", nounwind
entry:
    %sz0 = cmp_eq.i16 %sz, 0
    br %sz0, ret_null, nonzero
ret_null:
    call @free(%p)
    %nullp = inttoptr.ptr 0
    ret %nullp
nonzero:
    %pi = ptrtoint.i16 %p
    %z = cmp_eq.i16 %pi, 0
    br %z, just_malloc, copy
just_malloc:
    %m = call @malloc(%sz)
    ret %m
copy:
    %hp = ptr_add.i16 %p, -4
    %old_sz = load.i16 %hp, align 2
    %np = call @malloc(%sz)
    %npi = ptrtoint.i16 %np
    %fail = cmp_eq.i16 %npi, 0
    br %fail, done, do_copy
do_copy:
    %lt = cmp_lt_u.i16 %old_sz, %sz
    %cp_n = select.i16 %lt, %old_sz, %sz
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
    %c16 = trunc.i16 %c
    %b16 = and.i16 %c16, 255
    call @_pir_pic_putc(%b16)
    %r32 = zext.i32 %b16
    ret %r32
.endproc

.proc export @puts (%s: ptr) : i32, cc "c", nounwind
entry:
    jmp loop(0)
loop (%i: i16):
    %p = ptr_add.i16 %s, %i
    %c = load.i8 %p, align 1
    %z = cmp_eq.i8 %c, 0
    br %z, nl, emit
emit:
    %c16 = zext.i16 %c
    call @_pir_pic_putc(%c16)
    %ni = add.i16 %i, 1
    jmp loop(%ni)
nl:
    call @_pir_pic_putc(10)
    %tot = add.i16 %i, 1
    %r32 = zext.i32 %tot
    ret %r32
.endproc

.proc @_print_str (%s: ptr) : i16, nounwind
entry:
    jmp loop(0)
loop (%i: i16):
    %p = ptr_add.i16 %s, %i
    %c = load.i8 %p, align 1
    %z = cmp_eq.i8 %c, 0
    br %z, done, emit
emit:
    %c16 = zext.i16 %c
    call @_pir_pic_putc(%c16)
    %ni = add.i16 %i, 1
    jmp loop(%ni)
done:
    ret %i
.endproc

.proc @_print_uint_pad (%v: i64, %base: i64, %upper: i16, %width: i16, %zpad: i16) : i16, nounwind
entry:
    %buf = alloca array(32, i8), align 2
    %qp = alloca i64, align 2
    %rp = alloca i64, align 2
    %is_hi = cmp_ne.i16 %upper, 0
    %hi_p = addr @_hex_hi
    %lo_p = addr @_hex_lo
    %digs = select.ptr %is_hi, %hi_p, %lo_p
    %is_z = cmp_eq.i64 %v, 0
    br %is_z, put_zero, dloop(%v, 0)
put_zero:
    store.i8 48, %buf, align 1
    jmp pad_start(1)
dloop (%cur: i64, %n: i16):
    %done = cmp_eq.i64 %cur, 0
    br %done, pad_start(%n), dbody
dbody:
    call @_u64_divmod(%cur, %base, %qp, %rp)
    %q = load.i64 %qp, align 2
    %r = load.i64 %rp, align 2
    %ri = trunc.i16 %r
    %dp = ptr_add.i16 %digs, %ri
    %ch = load.i8 %dp, align 1
    %bp = ptr_add.i16 %buf, %n
    store.i8 %ch, %bp, align 1
    %nn = add.i16 %n, 1
    jmp dloop(%q, %nn)
pad_start (%ndig: i16):
    %need_pad = cmp_gt_s.i16 %width, %ndig
    %pad_cnt0 = sub.i16 %width, %ndig
    %pad_cnt = select.i16 %need_pad, %pad_cnt0, 0
    %is_zp = cmp_ne.i16 %zpad, 0
    %pad_ch = select.i16 %is_zp, 48, 32
    jmp pad_loop(%pad_cnt)
pad_loop (%pc: i16):
    %pdone = cmp_le_s.i16 %pc, 0
    br %pdone, ploop(%ndig), pad_body
pad_body:
    call @_pir_pic_putc(%pad_ch)
    %pc1 = sub.i16 %pc, 1
    jmp pad_loop(%pc1)
ploop (%k: i16):
    %donep = cmp_eq.i16 %k, 0
    br %donep, ret_tot, pbody
pbody:
    %k1 = sub.i16 %k, 1
    %bp2 = ptr_add.i16 %buf, %k1
    %ch2 = load.i8 %bp2, align 1
    %ch16 = zext.i16 %ch2
    call @_pir_pic_putc(%ch16)
    jmp ploop(%k1)
ret_tot:
    %tot = add.i16 %ndig, %pad_cnt
    ret %tot
.endproc

.proc @_print_double (%v0: f64, %prec0: i16) : i16, nounwind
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
    call @_pir_pic_putc(45)
    %nv = fneg.f64 %v0
    jmp chk_inf(%nv, 1)
chk_inf (%v: f64, %n0: i16):
    %abits = bitcast.i64 %v
    %infb = const.i64 9218868437227405312
    %is_inf = cmp_eq.i64 %abits, %infb
    br %is_inf, p_inf, chk_sci
p_inf:
    %si = addr @_str_inf
    %ni = call @_print_str(%si)
    %ti = add.i16 %n0, %ni
    ret %ti
chk_sci:
    %k1e18 = const.f64 1e18
    %big = fcmp_oge.f64 %v, %k1e18
    br %big, sci16(%v, 0), do_num(%v, -1)
sci16 (%vs16: f64, %se16: i16):
    %k1e16 = const.f64 1e16
    %g16 = fcmp_oge.f64 %vs16, %k1e16
    br %g16, sci16_s, sci8(%vs16, %se16)
sci16_s:
    %vs16n = fdiv.f64 %vs16, %k1e16
    %se16n = add.i16 %se16, 16
    jmp sci16(%vs16n, %se16n)
sci8 (%vs8: f64, %se8: i16):
    %k1e8 = const.f64 1e8
    %g8 = fcmp_oge.f64 %vs8, %k1e8
    br %g8, sci8_s, sci1(%vs8, %se8)
sci8_s:
    %vs8n = fdiv.f64 %vs8, %k1e8
    %se8n = add.i16 %se8, 8
    jmp sci8(%vs8n, %se8n)
sci1 (%vs1: f64, %se1: i16):
    %k10 = const.f64 10.0
    %g1 = fcmp_oge.f64 %vs1, %k10
    br %g1, sci1_s, do_num(%vs1, %se1)
sci1_s:
    %vs1n = fdiv.f64 %vs1, %k10
    %se1n = add.i16 %se1, 1
    jmp sci1(%vs1n, %se1n)
do_num (%vn: f64, %sci_e0: i16):
    %p_neg = cmp_lt_s.i16 %prec0, 0
    %p1 = select.i16 %p_neg, 6, %prec0
    %p_hi = cmp_gt_s.i16 %p1, 9
    %prec = select.i16 %p_hi, 9, %p1
    jmp sloop(0, 1)
sloop (%si2: i16, %sc: i32):
    %sdone = cmp_ge_s.i16 %si2, %prec
    br %sdone, fmt(%sc), sbody
sbody:
    %sc2 = mul.i32 %sc, 10
    %si3 = add.i16 %si2, 1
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
    %is_sci = cmp_ge_s.i16 %sci_e0, 0
    %ip_ge10 = cmp_ge_u.i64 %ipart1, 10
    %sci_ov = and.i8 %is_sci, %ip_ge10
    %one64 = const.i64 1
    %ipart = select.i64 %sci_ov, %one64, %ipart1
    %fpart = select.i32 %sci_ov, 0, %fpart1
    %sci_e1 = add.i16 %sci_e0, 1
    %sci_e = select.i16 %sci_ov, %sci_e1, %sci_e0
    %n1 = call @_print_uint_pad(%ipart, 10, 0, 0, 0)
    %tot1 = add.i16 %n0, %n1
    %has_p = cmp_gt_s.i16 %prec, 0
    br %has_p, do_frac, chk_exp(%tot1)
do_frac:
    call @_pir_pic_putc(46)
    %tot2 = add.i16 %tot1, 1
    %fbuf = alloca array(16, i8), align 2
    %pm1 = sub.i16 %prec, 1
    jmp floop(%pm1, %fpart)
floop (%fi: i16, %fpv: i32):
    %fdone = cmp_lt_s.i16 %fi, 0
    br %fdone, fprint(0), fbody
fbody:
    %dig = rem_u.i32 %fpv, 10
    %fpn = div_u.i32 %fpv, 10
    %ch = add.i32 %dig, 48
    %ch8 = trunc.i8 %ch
    %bp = ptr_add.i16 %fbuf, %fi
    store.i8 %ch8, %bp, align 1
    %fi2 = sub.i16 %fi, 1
    jmp floop(%fi2, %fpn)
fprint (%pi: i16):
    %pdone = cmp_ge_s.i16 %pi, %prec
    br %pdone, frac_end, fpbody
fpbody:
    %bp2 = ptr_add.i16 %fbuf, %pi
    %c8 = load.i8 %bp2, align 1
    %c16 = zext.i16 %c8
    call @_pir_pic_putc(%c16)
    %pi2 = add.i16 %pi, 1
    jmp fprint(%pi2)
frac_end:
    %tot3 = add.i16 %tot2, %prec
    jmp chk_exp(%tot3)
chk_exp (%tot_e: i16):
    br %is_sci, emit_exp, done(%tot_e)
emit_exp:
    call @_pir_pic_putc(101)
    call @_pir_pic_putc(43)
    %se64 = zext.i64 %sci_e
    %ne = call @_print_uint_pad(%se64, 10, 0, 2, 1)
    %te2 = add.i16 %tot_e, 2
    %te3 = add.i16 %te2, %ne
    jmp done(%te3)
done (%res: i16):
    ret %res
.endproc

.proc export @printf (%fmt: ptr, ...) : i32, cc "c", nounwind
entry:
    %ap = alloca va_list
    va_start %ap
    jmp loop(%fmt, 0)
loop (%s: ptr, %tot: i16):
    %c = load.i8 %s, align 1
    %z = cmp_eq.i8 %c, 0
    br %z, finish(%tot), check_pct
check_pct:
    %is_pct = cmp_eq.i8 %c, 37
    br %is_pct, spec_start, plain
plain:
    %c16 = zext.i16 %c
    call @_pir_pic_putc(%c16)
    %s1 = ptr_add.i16 %s, 1
    %t1 = add.i16 %tot, 1
    jmp loop(%s1, %t1)
spec_start:
    %s2 = ptr_add.i16 %s, 1
    %c2 = load.i8 %s2, align 1
    %is_p2 = cmp_eq.i8 %c2, 37
    br %is_p2, emit_pct, skip_flags(%s2, 0)
emit_pct:
    call @_pir_pic_putc(37)
    %s3 = ptr_add.i16 %s2, 1
    %t2 = add.i16 %tot, 1
    jmp loop(%s3, %t2)
skip_flags (%sf: ptr, %zp: i16):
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
    %zp1 = select.i16 %f4, 1, %zp
    br %is_fl, sf_next(%zp1), read_width(%sf, %zp, 0)
sf_next (%zpn: i16):
    %sf2 = ptr_add.i16 %sf, 1
    jmp skip_flags(%sf2, %zpn)
read_width (%sw: ptr, %zpw: i16, %wd: i16):
    %cw = load.i8 %sw, align 1
    %ge0 = cmp_ge_u.i8 %cw, 48
    %le9 = cmp_le_u.i8 %cw, 57
    %isd = and.i8 %ge0, %le9
    br %isd, sw_next, check_dot(%sw, %zpw, %wd)
sw_next:
    %wd10 = mul.i16 %wd, 10
    %cw16 = zext.i16 %cw
    %dw = sub.i16 %cw16, 48
    %wdn = add.i16 %wd10, %dw
    %sw2 = ptr_add.i16 %sw, 1
    jmp read_width(%sw2, %zpw, %wdn)
check_dot (%sd: ptr, %zpd: i16, %wdd: i16):
    %cd = load.i8 %sd, align 1
    %is_dot = cmp_eq.i8 %cd, 46
    br %is_dot, dot_start, check_len(%sd, %zpd, %wdd, -1)
dot_start:
    %sd1 = ptr_add.i16 %sd, 1
    jmp prec_loop(%sd1, 0)
prec_loop (%sp: ptr, %pr: i16):
    %cp = load.i8 %sp, align 1
    %pge = cmp_ge_u.i8 %cp, 48
    %ple = cmp_le_u.i8 %cp, 57
    %pisd = and.i8 %pge, %ple
    br %pisd, prec_step, check_len(%sp, %zpd, %wdd, %pr)
prec_step:
    %pr10 = mul.i16 %pr, 10
    %cp16 = zext.i16 %cp
    %dv = sub.i16 %cp16, 48
    %prn = add.i16 %pr10, %dv
    %sp2 = ptr_add.i16 %sp, 1
    jmp prec_loop(%sp2, %prn)
check_len (%sl: ptr, %zpl: i16, %wdl: i16, %prec_l: i16):
    %cl = load.i8 %sl, align 1
    %is_l = cmp_eq.i8 %cl, 108
    br %is_l, len_l1, dispatch(%sl, %zpl, %wdl, %prec_l, 0)
len_l1:
    %sl1 = ptr_add.i16 %sl, 1
    %cl1 = load.i8 %sl1, align 1
    %is_ll1 = cmp_eq.i8 %cl1, 108
    br %is_ll1, len_l2, dispatch(%sl1, %zpl, %wdl, %prec_l, 0)
len_l2:
    %sl2 = ptr_add.i16 %sl1, 1
    jmp dispatch(%sl2, %zpl, %wdl, %prec_l, 1)
dispatch (%sc: ptr, %zpc: i16, %wdc: i16, %prec: i16, %is_ll: i16):
    %cc = load.i8 %sc, align 1
    %snext = ptr_add.i16 %sc, 1
    %cc16 = zext.i16 %cc
    switch.i16 %cc16, loop(%snext, %tot)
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
    %ll_b = cmp_ne.i16 %is_ll, 0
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
    call @_pir_pic_putc(45)
    %z64 = const.i64 0
    %ab = sub.i64 %z64, %dv2
    %nd = call @_print_uint_pad(%ab, 10, 0, %wdc, %zpc)
    %nt1 = add.i16 %tot, 1
    %nt2 = add.i16 %nt1, %nd
    jmp loop(%snext, %nt2)
d_pos:
    %np = call @_print_uint_pad(%dv2, 10, 0, %wdc, %zpc)
    %ntp = add.i16 %tot, %np
    jmp loop(%snext, %ntp)
fmt_u:
    %ull_b = cmp_ne.i16 %is_ll, 0
    br %ull_b, u_64, u_32
u_64:
    %uv64 = va_arg.i64 %ap
    jmp u_emit(%uv64)
u_32:
    %uv32 = va_arg.i32 %ap
    %uz64 = zext.i64 %uv32
    jmp u_emit(%uz64)
u_emit (%uv: i64):
    %nu = call @_print_uint_pad(%uv, 10, 0, %wdc, %zpc)
    %ntu = add.i16 %tot, %nu
    jmp loop(%snext, %ntu)
fmt_x:
    %xll_b = cmp_ne.i16 %is_ll, 0
    br %xll_b, x_64, x_32
x_64:
    %xv64 = va_arg.i64 %ap
    jmp x_emit(%xv64, 0)
x_32:
    %xv32 = va_arg.i32 %ap
    %xz64 = zext.i64 %xv32
    jmp x_emit(%xz64, 0)
fmt_X:
    %Xll_b = cmp_ne.i16 %is_ll, 0
    br %Xll_b, X_64, X_32
X_64:
    %Xv64 = va_arg.i64 %ap
    jmp x_emit(%Xv64, 1)
X_32:
    %Xv32 = va_arg.i32 %ap
    %Xz64 = zext.i64 %Xv32
    jmp x_emit(%Xz64, 1)
x_emit (%xv: i64, %up: i16):
    %nx = call @_print_uint_pad(%xv, 16, %up, %wdc, %zpc)
    %ntx = add.i16 %tot, %nx
    jmp loop(%snext, %ntx)
fmt_f:
    %fv = va_arg.f64 %ap
    %nf = call @_print_double(%fv, %prec)
    %ntf = add.i16 %tot, %nf
    jmp loop(%snext, %ntf)
fmt_c:
    %cv = va_arg.i32 %ap
    %c16c = trunc.i16 %cv
    %cb = and.i16 %c16c, 255
    call @_pir_pic_putc(%cb)
    %ntc = add.i16 %tot, 1
    jmp loop(%snext, %ntc)
fmt_s:
    %sv = va_arg.ptr %ap
    %svi = ptrtoint.i16 %sv
    %sn = cmp_eq.i16 %svi, 0
    %np0 = addr @_str_null
    %str = select.ptr %sn, %np0, %sv
    %ns = call @_print_str(%str)
    %nts = add.i16 %tot, %ns
    jmp loop(%snext, %nts)
finish (%final: i16):
    va_end %ap
    %r32 = sext.i32 %final
    ret %r32
.endproc

.proc export @exit (%code: i32) : void, cc "c", noreturn
entry:
    %c16 = trunc.i16 %code
    %c = and.i16 %c16, 255
    call @_pir_pic_exit(%c)
    trap
.endproc

.proc export @abort () : void, cc "c", noreturn
entry:
    call @_pir_pic_exit(132)
    trap
.endproc

.proc @_shr192_sticky (%w: ptr, %sh: i16) : void, nounwind
entry:
    %le0 = cmp_le_s.i16 %sh, 0
    br %le0, done_ret, chk_big
done_ret:
    ret
chk_big:
    %p1 = ptr_add.i16 %w, 8
    %p2 = ptr_add.i16 %w, 16
    %w0 = load.i64 %w, align 2
    %w1 = load.i64 %p1, align 2
    %w2 = load.i64 %p2, align 2
    %big = cmp_ge_s.i16 %sh, 191
    br %big, all_sticky, loop(%w0, %w1, %w2, %sh, 0)
all_sticky:
    %o01 = or.i64 %w0, %w1
    %o012 = or.i64 %o01, %w2
    %nzb = cmp_ne.i64 %o012, 0
    %nz = zext.i64 %nzb
    %z0 = const.i64 0
    store.i64 %nz, %w, align 2
    store.i64 %z0, %p1, align 2
    store.i64 %z0, %p2, align 2
    ret
loop (%c0: i64, %c1: i64, %c2: i64, %s: i16, %st: i64):
    %ge64 = cmp_ge_s.i16 %s, 64
    br %ge64, step64, chk_rem
step64:
    %nz0 = cmp_ne.i64 %c0, 0
    %nz0_64 = zext.i64 %nz0
    %st1 = or.i64 %st, %nz0_64
    %s1 = sub.i16 %s, 64
    jmp loop(%c1, %c2, 0, %s1, %st1)
chk_rem:
    %gt0 = cmp_gt_s.i16 %s, 0
    br %gt0, shift_rem, finish(%c0, %c1, %c2, %st)
shift_rem:
    %s64 = zext.i64 %s
    %rs16 = sub.i16 64, %s
    %rs64 = zext.i64 %rs16
    %one = const.i64 1
    %sh1 = shl.i64 %one, %s64
    %msk = sub.i64 %sh1, 1
    %lost = and.i64 %c0, %msk
    %lnz = cmp_ne.i64 %lost, 0
    %lnz64 = zext.i64 %lnz
    %st2 = or.i64 %st, %lnz64
    %a0 = shr.i64 %c0, %s64
    %b0 = shl.i64 %c1, %rs64
    %n0 = or.i64 %a0, %b0
    %a1 = shr.i64 %c1, %s64
    %b1 = shl.i64 %c2, %rs64
    %n1 = or.i64 %a1, %b1
    %n2 = shr.i64 %c2, %s64
    jmp finish(%n0, %n1, %n2, %st2)
finish (%f0: i64, %f1: i64, %f2: i64, %fst: i64):
    %r0 = or.i64 %f0, %fst
    store.i64 %r0, %w, align 2
    store.i64 %f1, %p1, align 2
    store.i64 %f2, %p2, align 2
    ret
.endproc

.proc export @fma (%a: f64, %b: f64, %c: f64) : f64, cc "c", nounwind
entry:
    %buf = alloca array(3, i64), align 2
    %buf1 = ptr_add.i16 %buf, 8
    %buf2 = ptr_add.i16 %buf, 16
    %au = bitcast.i64 %a
    %bu = bitcast.i64 %b
    %cu = bitcast.i64 %c
    %sa = shr.i64 %au, 63
    %sb = shr.i64 %bu, 63
    %sc = shr.i64 %cu, 63
    %sp = xor.i64 %sa, %sb
    %ea_s = shr.i64 %au, 52
    %ea_m = and.i64 %ea_s, 2047
    %ea0 = trunc.i16 %ea_m
    %eb_s = shr.i64 %bu, 52
    %eb_m = and.i64 %eb_s, 2047
    %eb0 = trunc.i16 %eb_m
    %ec_s = shr.i64 %cu, 52
    %ec_m = and.i64 %ec_s, 2047
    %ec0 = trunc.i16 %ec_m
    %mmask = const.i64 0xFFFFFFFFFFFFF
    %ma0 = and.i64 %au, %mmask
    %mb0 = and.i64 %bu, %mmask
    %mc0 = and.i64 %cu, %mmask
    %qnan_b = const.i64 0x7FF8000000000000
    %inf_b = const.i64 0x7FF0000000000000
    %ea_inf = cmp_eq.i16 %ea0, 2047
    %eb_inf = cmp_eq.i16 %eb0, 2047
    %ec_inf = cmp_eq.i16 %ec0, 2047
    %ma_nz = cmp_ne.i64 %ma0, 0
    %mb_nz = cmp_ne.i64 %mb0, 0
    %mc_nz = cmp_ne.i64 %mc0, 0
    %a_nan = and.i8 %ea_inf, %ma_nz
    %b_nan = and.i8 %eb_inf, %mb_nz
    %c_nan = and.i8 %ec_inf, %mc_nz
    %ab_nan = or.i8 %a_nan, %b_nan
    %any_nan = or.i8 %ab_nan, %c_nan
    br %any_nan, ret_qnan, chk_inf0
ret_qnan:
    %qnan_f = bitcast.f64 %qnan_b
    ret %qnan_f
chk_inf0:
    %ea_z = cmp_eq.i16 %ea0, 0
    %eb_z = cmp_eq.i16 %eb0, 0
    %ec_z = cmp_eq.i16 %ec0, 0
    %ma_z = cmp_eq.i64 %ma0, 0
    %mb_z = cmp_eq.i64 %mb0, 0
    %mc_z = cmp_eq.i64 %mc0, 0
    %a_zero = and.i8 %ea_z, %ma_z
    %b_zero = and.i8 %eb_z, %mb_z
    %c_zero = and.i8 %ec_z, %mc_z
    %i0a = and.i8 %ea_inf, %b_zero
    %i0b = and.i8 %eb_inf, %a_zero
    %inf_x_0 = or.i8 %i0a, %i0b
    br %inf_x_0, ret_qnan, chk_ab_inf
chk_ab_inf:
    %ab_inf = or.i8 %ea_inf, %eb_inf
    br %ab_inf, handle_ab_inf, chk_c_inf
handle_ab_inf:
    %sdiff = cmp_ne.i64 %sp, %sc
    %inf_cancel = and.i8 %ec_inf, %sdiff
    br %inf_cancel, ret_qnan, ret_sp_inf
ret_sp_inf:
    %sp_s = shl.i64 %sp, 63
    %spi = or.i64 %sp_s, %inf_b
    %spif = bitcast.f64 %spi
    ret %spif
chk_c_inf:
    br %ec_inf, ret_c, chk_ab_zero
ret_c:
    ret %c
chk_ab_zero:
    %ab_zero = or.i8 %a_zero, %b_zero
    br %ab_zero, handle_ab_zero, norm_a_chk
handle_ab_zero:
    br %c_zero, ret_zero_sign, ret_c
ret_zero_sign:
    %sz = and.i64 %sp, %sc
    %szs = shl.i64 %sz, 63
    %szf = bitcast.f64 %szs
    ret %szf
norm_a_chk:
    %imp = const.i64 0x10000000000000
    br %ea_z, norm_a_loop(1, %ma0), norm_a_set
norm_a_set:
    %ma_n = or.i64 %ma0, %imp
    jmp norm_b_chk(%ea0, %ma_n)
norm_a_loop (%ea_l: i16, %ma_l: i64):
    %a_hi = and.i64 %ma_l, %imp
    %a_done = cmp_ne.i64 %a_hi, 0
    br %a_done, norm_b_chk(%ea_l, %ma_l), norm_a_step
norm_a_step:
    %ma_next = shl.i64 %ma_l, 1
    %ea_next = sub.i16 %ea_l, 1
    jmp norm_a_loop(%ea_next, %ma_next)
norm_b_chk (%ea: i16, %ma: i64):
    br %eb_z, norm_b_loop(1, %mb0), norm_b_set
norm_b_set:
    %mb_n = or.i64 %mb0, %imp
    jmp do_mul(%eb0, %mb_n)
norm_b_loop (%eb_l: i16, %mb_l: i64):
    %b_hi = and.i64 %mb_l, %imp
    %b_done = cmp_ne.i64 %b_hi, 0
    br %b_done, do_mul(%eb_l, %mb_l), norm_b_step
norm_b_step:
    %mb_next = shl.i64 %mb_l, 1
    %eb_next = sub.i16 %eb_l, 1
    jmp norm_b_loop(%eb_next, %mb_next)
do_mul (%eb: i16, %mb: i64):
    %m32 = const.i64 0xFFFFFFFF
    %a0 = and.i64 %ma, %m32
    %a1 = shr.i64 %ma, 32
    %b0 = and.i64 %mb, %m32
    %b1 = shr.i64 %mb, 32
    %p00 = mul.i64 %a0, %b0
    %p01 = mul.i64 %a0, %b1
    %p10 = mul.i64 %a1, %b0
    %p11 = mul.i64 %a1, %b1
    %p00_hi = shr.i64 %p00, 32
    %p01_lo = and.i64 %p01, %m32
    %p10_lo = and.i64 %p10, %m32
    %mid0 = add.i64 %p00_hi, %p01_lo
    %mid = add.i64 %mid0, %p10_lo
    %p00_lo = and.i64 %p00, %m32
    %mid_sh = shl.i64 %mid, 32
    %plo = or.i64 %p00_lo, %mid_sh
    %p01_hi = shr.i64 %p01, 32
    %p10_hi = shr.i64 %p10, 32
    %mid_hi = shr.i64 %mid, 32
    %phi0 = add.i64 %p11, %p01_hi
    %phi1 = add.i64 %phi0, %p10_hi
    %phi = add.i64 %phi1, %mid_hi
    %ep_a = sub.i16 %ea, 1023
    %ep_b = sub.i16 %eb, 1023
    %ep0 = add.i16 %ep_a, %ep_b
    %b41 = const.i64 0x20000000000
    %hi_bit = and.i64 %phi, %b41
    %has41 = cmp_ne.i64 %hi_bit, 0
    br %has41, prod_hi, prod_lo
prod_hi:
    %ep_h = add.i16 %ep0, 1
    %ph_s = shl.i64 %phi, 20
    %pl_s = shr.i64 %plo, 44
    %p2_h = or.i64 %ph_s, %pl_s
    %p1_h = shl.i64 %plo, 20
    jmp prod_done(%ep_h, 0, %p1_h, %p2_h)
prod_lo:
    %ph_l = shl.i64 %phi, 21
    %pl_l = shr.i64 %plo, 43
    %p2_l = or.i64 %ph_l, %pl_l
    %p1_l = shl.i64 %plo, 21
    jmp prod_done(%ep0, 0, %p1_l, %p2_l)
prod_done (%ep: i16, %p0: i64, %p1: i64, %p2: i64):
    br %c_zero, have_r(%ep, %p0, %p1, %p2, %sp), norm_c_chk
norm_c_chk:
    br %ec_z, norm_c_loop(1, %mc0), norm_c_set
norm_c_set:
    %mc_n = or.i64 %mc0, %imp
    jmp align_pc(%ec0, %mc_n)
norm_c_loop (%ec_l: i16, %mc_l: i64):
    %c_hi = and.i64 %mc_l, %imp
    %c_done = cmp_ne.i64 %c_hi, 0
    br %c_done, align_pc(%ec_l, %mc_l), norm_c_step
norm_c_step:
    %mc_next = shl.i64 %mc_l, 1
    %ec_next = sub.i16 %ec_l, 1
    jmp norm_c_loop(%ec_next, %mc_next)
align_pc (%ec: i16, %mc: i64):
    %ec_unb = sub.i16 %ec, 1023
    %cv2_0 = shl.i64 %mc, 9
    %ep_ge = cmp_ge_s.i16 %ep, %ec_unb
    br %ep_ge, shift_c, shift_p
shift_c:
    %diff_c = sub.i16 %ep, %ec_unb
    %dc_pos = cmp_gt_s.i16 %diff_c, 0
    br %dc_pos, do_shift_c, aligned(%ep, %p0, %p1, %p2, 0, 0, %cv2_0)
do_shift_c:
    %z64_c = const.i64 0
    store.i64 %z64_c, %buf, align 2
    store.i64 %z64_c, %buf1, align 2
    store.i64 %cv2_0, %buf2, align 2
    call @_shr192_sticky(%buf, %diff_c)
    %cv0_s = load.i64 %buf, align 2
    %cv1_s = load.i64 %buf1, align 2
    %cv2_s = load.i64 %buf2, align 2
    jmp aligned(%ep, %p0, %p1, %p2, %cv0_s, %cv1_s, %cv2_s)
shift_p:
    %diff_p = sub.i16 %ec_unb, %ep
    store.i64 %p0, %buf, align 2
    store.i64 %p1, %buf1, align 2
    store.i64 %p2, %buf2, align 2
    call @_shr192_sticky(%buf, %diff_p)
    %p0_s = load.i64 %buf, align 2
    %p1_s = load.i64 %buf1, align 2
    %p2_s = load.i64 %buf2, align 2
    jmp aligned(%ec_unb, %p0_s, %p1_s, %p2_s, 0, 0, %cv2_0)
aligned (%er0: i16, %ap0: i64, %ap1: i64, %ap2: i64, %ac0: i64, %ac1: i64, %ac2: i64):
    %same_s = cmp_eq.i64 %sp, %sc
    br %same_s, do_add, cmp_hi2
do_add:
    %ar0 = add.i64 %ap0, %ac0
    %c0_b = cmp_lt_u.i64 %ar0, %ap0
    %c0 = zext.i64 %c0_b
    %s1 = add.i64 %ap1, %ac1
    %c1a = cmp_lt_u.i64 %s1, %ap1
    %ar1 = add.i64 %s1, %c0
    %c1b = cmp_lt_u.i64 %ar1, %s1
    %c1_b = or.i8 %c1a, %c1b
    %c1 = zext.i64 %c1_b
    %s2 = add.i64 %ap2, %ac2
    %ar2 = add.i64 %s2, %c1
    jmp have_r(%er0, %ar0, %ar1, %ar2, %sp)
cmp_hi2:
    %ne2 = cmp_ne.i64 %ap2, %ac2
    br %ne2, cmp2_gt, cmp_hi1
cmp2_gt:
    %gt2 = cmp_gt_u.i64 %ap2, %ac2
    br %gt2, sub_p_c, sub_c_p
cmp_hi1:
    %ne1 = cmp_ne.i64 %ap1, %ac1
    br %ne1, cmp1_gt, cmp_hi0
cmp1_gt:
    %gt1 = cmp_gt_u.i64 %ap1, %ac1
    br %gt1, sub_p_c, sub_c_p
cmp_hi0:
    %ne0 = cmp_ne.i64 %ap0, %ac0
    br %ne0, cmp0_gt, ret_pos_zero
cmp0_gt:
    %gt0 = cmp_gt_u.i64 %ap0, %ac0
    br %gt0, sub_p_c, sub_c_p
ret_pos_zero:
    %pz = const.f64 0.0
    ret %pz
sub_p_c:
    jmp do_sub(%ap0, %ap1, %ap2, %ac0, %ac1, %ac2, %sp)
sub_c_p:
    jmp do_sub(%ac0, %ac1, %ac2, %ap0, %ap1, %ap2, %sc)
do_sub (%h0: i64, %h1: i64, %h2: i64, %l0: i64, %l1: i64, %l2: i64, %sr_s: i64):
    %sr0 = sub.i64 %h0, %l0
    %bw0_b = cmp_lt_u.i64 %h0, %l0
    %bw0 = zext.i64 %bw0_b
    %d1 = sub.i64 %h1, %l1
    %bw1a = cmp_lt_u.i64 %h1, %l1
    %sr1 = sub.i64 %d1, %bw0
    %bw1b = cmp_lt_u.i64 %d1, %bw0
    %bw1_b = or.i8 %bw1a, %bw1b
    %bw1 = zext.i64 %bw1_b
    %d2 = sub.i64 %h2, %l2
    %sr2 = sub.i64 %d2, %bw1
    jmp have_r(%er0, %sr0, %sr1, %sr2, %sr_s)
have_r (%er_w: i16, %r0_w: i64, %r1_w: i64, %r2_w: i64, %sr: i64):
    %r2_z = cmp_eq.i64 %r2_w, 0
    br %r2_z, shift_word, chk_ovf(%er_w, %r0_w, %r1_w, %r2_w)
shift_word:
    %er_w1 = sub.i16 %er_w, 64
    jmp have_r(%er_w1, 0, %r0_w, %r1_w, %sr)
chk_ovf (%er_o: i16, %r0_o: i64, %r1_o: i64, %r2_o: i64):
    %ov = shr.i64 %r2_o, 62
    %has_ov = cmp_ne.i64 %ov, 0
    br %has_ov, shr1_ovf, norm_l(%er_o, %r0_o, %r1_o, %r2_o)
shr1_ovf:
    %st1 = and.i64 %r0_o, 1
    %o0a = shr.i64 %r0_o, 1
    %o0b = shl.i64 %r1_o, 63
    %o0c = or.i64 %o0a, %o0b
    %nr0_o = or.i64 %o0c, %st1
    %o1a = shr.i64 %r1_o, 1
    %o1b = shl.i64 %r2_o, 63
    %nr1_o = or.i64 %o1a, %o1b
    %nr2_o = shr.i64 %r2_o, 1
    %ner_o = add.i16 %er_o, 1
    jmp chk_ovf(%ner_o, %nr0_o, %nr1_o, %nr2_o)
norm_l (%er_l: i16, %r0_l: i64, %r1_l: i64, %r2_l: i64):
    %b61 = const.i64 0x2000000000000000
    %t61 = and.i64 %r2_l, %b61
    %n_done = cmp_ne.i64 %t61, 0
    br %n_done, chk_sub(%er_l, %r0_l, %r1_l, %r2_l), shl1_step
shl1_step:
    %l2a = shl.i64 %r2_l, 1
    %l2b = shr.i64 %r1_l, 63
    %nr2_l = or.i64 %l2a, %l2b
    %l1a = shl.i64 %r1_l, 1
    %l1b = shr.i64 %r0_l, 63
    %nr1_l = or.i64 %l1a, %l1b
    %nr0_l = shl.i64 %r0_l, 1
    %ner_l = sub.i16 %er_l, 1
    jmp norm_l(%ner_l, %nr0_l, %nr1_l, %nr2_l)
chk_sub (%er_f: i16, %r0_f: i64, %r1_f: i64, %r2_f: i64):
    %ebias0 = add.i16 %er_f, 1023
    %is_sub = cmp_le_s.i16 %ebias0, 0
    br %is_sub, do_sub_sh, do_round(%ebias0, %r0_f, %r1_f, %r2_f)
do_sub_sh:
    %sh_sub = sub.i16 1, %ebias0
    store.i64 %r0_f, %buf, align 2
    store.i64 %r1_f, %buf1, align 2
    store.i64 %r2_f, %buf2, align 2
    call @_shr192_sticky(%buf, %sh_sub)
    %r0_sub = load.i64 %buf, align 2
    %r1_sub = load.i64 %buf1, align 2
    %r2_sub = load.i64 %buf2, align 2
    jmp do_round(0, %r0_sub, %r1_sub, %r2_sub)
do_round (%ebias: i16, %rr0: i64, %rr1: i64, %rr2: i64):
    %sig0 = shr.i64 %rr2, 9
    %g_s = shr.i64 %rr2, 8
    %g_bit = and.i64 %g_s, 1
    %g_nz = cmp_ne.i64 %g_bit, 0
    %low8 = and.i64 %rr2, 255
    %st_a = or.i64 %low8, %rr1
    %st_b = or.i64 %st_a, %rr0
    %st_nz = cmp_ne.i64 %st_b, 0
    %sig_lsb = and.i64 %sig0, 1
    %sig_odd = cmp_ne.i64 %sig_lsb, 0
    %st_or_odd = or.i8 %st_nz, %sig_odd
    %rup = and.i8 %g_nz, %st_or_odd
    br %rup, inc_sig, pack(%ebias, %sig0)
inc_sig:
    %sig1 = add.i64 %sig0, 1
    %ebi_z = cmp_eq.i16 %ebias, 0
    br %ebi_z, inc_sub, inc_norm
inc_sub:
    %c_sub = cmp_eq.i64 %sig1, %imp
    br %c_sub, pack(1, 0), pack(0, %sig1)
inc_norm:
    %b53 = const.i64 0x20000000000000
    %c_norm = cmp_eq.i64 %sig1, %b53
    br %c_norm, inc_carry, pack(%ebias, %sig1)
inc_carry:
    %sig2 = shr.i64 %sig1, 1
    %eb1 = add.i16 %ebias, 1
    jmp pack(%eb1, %sig2)
pack (%ef: i16, %sigf: i64):
    %ovf_e = cmp_ge_s.i16 %ef, 2047
    br %ovf_e, ret_ovf_inf, ret_norm
ret_ovf_inf:
    %sr_s1 = shl.i64 %sr, 63
    %ri = or.i64 %sr_s1, %inf_b
    %rif = bitcast.f64 %ri
    ret %rif
ret_norm:
    %sr_s2 = shl.i64 %sr, 63
    %ef64 = zext.i64 %ef
    %ef_s = shl.i64 %ef64, 52
    %mf = and.i64 %sigf, %mmask
    %r_se = or.i64 %sr_s2, %ef_s
    %r_all = or.i64 %r_se, %mf
    %res_f = bitcast.f64 %r_all
    ret %res_f
.endproc

.proc export @fmaf (%a: f32, %b: f32, %c: f32) : f32, cc "c", nounwind
entry:
    %au = bitcast.i32 %a
    %bu = bitcast.i32 %b
    %cu = bitcast.i32 %c
    %sa = shr.i32 %au, 31
    %sb = shr.i32 %bu, 31
    %sc = shr.i32 %cu, 31
    %sp = xor.i32 %sa, %sb
    %ea_s = shr.i32 %au, 23
    %ea_m = and.i32 %ea_s, 255
    %ea0 = trunc.i16 %ea_m
    %eb_s = shr.i32 %bu, 23
    %eb_m = and.i32 %eb_s, 255
    %eb0 = trunc.i16 %eb_m
    %ec_s = shr.i32 %cu, 23
    %ec_m = and.i32 %ec_s, 255
    %ec0 = trunc.i16 %ec_m
    %mmask = const.i32 0x7FFFFF
    %ma0 = and.i32 %au, %mmask
    %mb0 = and.i32 %bu, %mmask
    %mc0 = and.i32 %cu, %mmask
    %qnan_b = const.i32 0x7FC00000
    %inf_b = const.i32 0x7F800000
    %ea_inf = cmp_eq.i16 %ea0, 255
    %eb_inf = cmp_eq.i16 %eb0, 255
    %ec_inf = cmp_eq.i16 %ec0, 255
    %ma_nz = cmp_ne.i32 %ma0, 0
    %mb_nz = cmp_ne.i32 %mb0, 0
    %mc_nz = cmp_ne.i32 %mc0, 0
    %a_nan = and.i8 %ea_inf, %ma_nz
    %b_nan = and.i8 %eb_inf, %mb_nz
    %c_nan = and.i8 %ec_inf, %mc_nz
    %ab_nan = or.i8 %a_nan, %b_nan
    %any_nan = or.i8 %ab_nan, %c_nan
    br %any_nan, ret_qnan, chk_inf0
ret_qnan:
    %qnan_f = bitcast.f32 %qnan_b
    ret %qnan_f
chk_inf0:
    %ea_z = cmp_eq.i16 %ea0, 0
    %eb_z = cmp_eq.i16 %eb0, 0
    %ec_z = cmp_eq.i16 %ec0, 0
    %ma_z = cmp_eq.i32 %ma0, 0
    %mb_z = cmp_eq.i32 %mb0, 0
    %mc_z = cmp_eq.i32 %mc0, 0
    %a_zero = and.i8 %ea_z, %ma_z
    %b_zero = and.i8 %eb_z, %mb_z
    %c_zero = and.i8 %ec_z, %mc_z
    %i0a = and.i8 %ea_inf, %b_zero
    %i0b = and.i8 %eb_inf, %a_zero
    %inf_x_0 = or.i8 %i0a, %i0b
    br %inf_x_0, ret_qnan, chk_ab_inf
chk_ab_inf:
    %ab_inf = or.i8 %ea_inf, %eb_inf
    br %ab_inf, handle_ab_inf, chk_c_inf
handle_ab_inf:
    %sdiff = cmp_ne.i32 %sp, %sc
    %inf_cancel = and.i8 %ec_inf, %sdiff
    br %inf_cancel, ret_qnan, ret_sp_inf
ret_sp_inf:
    %sp_s = shl.i32 %sp, 31
    %spi = or.i32 %sp_s, %inf_b
    %spif = bitcast.f32 %spi
    ret %spif
chk_c_inf:
    br %ec_inf, ret_c, chk_ab_zero
ret_c:
    ret %c
chk_ab_zero:
    %ab_zero = or.i8 %a_zero, %b_zero
    br %ab_zero, handle_ab_zero, norm_a_chk
handle_ab_zero:
    br %c_zero, ret_zero_sign, ret_c
ret_zero_sign:
    %sz = and.i32 %sp, %sc
    %szs = shl.i32 %sz, 31
    %szf = bitcast.f32 %szs
    ret %szf
norm_a_chk:
    %imp = const.i32 0x800000
    br %ea_z, norm_a_loop(1, %ma0), norm_a_set
norm_a_set:
    %ma_n = or.i32 %ma0, %imp
    jmp norm_b_chk(%ea0, %ma_n)
norm_a_loop (%ea_l: i16, %ma_l: i32):
    %a_hi = and.i32 %ma_l, %imp
    %a_done = cmp_ne.i32 %a_hi, 0
    br %a_done, norm_b_chk(%ea_l, %ma_l), norm_a_step
norm_a_step:
    %ma_next = shl.i32 %ma_l, 1
    %ea_next = sub.i16 %ea_l, 1
    jmp norm_a_loop(%ea_next, %ma_next)
norm_b_chk (%ea: i16, %ma: i32):
    br %eb_z, norm_b_loop(1, %mb0), norm_b_set
norm_b_set:
    %mb_n = or.i32 %mb0, %imp
    jmp do_mul(%eb0, %mb_n)
norm_b_loop (%eb_l: i16, %mb_l: i32):
    %b_hi = and.i32 %mb_l, %imp
    %b_done = cmp_ne.i32 %b_hi, 0
    br %b_done, do_mul(%eb_l, %mb_l), norm_b_step
norm_b_step:
    %mb_next = shl.i32 %mb_l, 1
    %eb_next = sub.i16 %eb_l, 1
    jmp norm_b_loop(%eb_next, %mb_next)
do_mul (%eb: i16, %mb: i32):
    %ma64 = zext.i64 %ma
    %mb64 = zext.i64 %mb
    %pm0 = mul.i64 %ma64, %mb64
    %ep_a = sub.i16 %ea, 127
    %ep_b = sub.i16 %eb, 127
    %ep0 = add.i16 %ep_a, %ep_b
    %b47 = const.i64 0x800000000000
    %hi_bit = and.i64 %pm0, %b47
    %has47 = cmp_ne.i64 %hi_bit, 0
    %ep_h = add.i16 %ep0, 1
    %pm_h = shl.i64 %pm0, 14
    %pm_l = shl.i64 %pm0, 15
    %ep = select.i16 %has47, %ep_h, %ep0
    %pm = select.i64 %has47, %pm_h, %pm_l
    br %c_zero, have_r(%ep, %pm, %sp), norm_c_chk
norm_c_chk:
    br %ec_z, norm_c_loop(1, %mc0), norm_c_set
norm_c_set:
    %mc_n = or.i32 %mc0, %imp
    jmp align_pc(%ec0, %mc_n)
norm_c_loop (%ec_l: i16, %mc_l: i32):
    %c_hi = and.i32 %mc_l, %imp
    %c_done = cmp_ne.i32 %c_hi, 0
    br %c_done, align_pc(%ec_l, %mc_l), norm_c_step
norm_c_step:
    %mc_next = shl.i32 %mc_l, 1
    %ec_next = sub.i16 %ec_l, 1
    jmp norm_c_loop(%ec_next, %mc_next)
align_pc (%ec: i16, %mc: i32):
    %ec_unb = sub.i16 %ec, 127
    %mc64 = zext.i64 %mc
    %cm = shl.i64 %mc64, 38
    %ep_ge = cmp_ge_s.i16 %ep, %ec_unb
    br %ep_ge, shift_c, shift_p
shift_c:
    %diff_c = sub.i16 %ep, %ec_unb
    %dc_big = cmp_ge_s.i16 %diff_c, 63
    br %dc_big, aligned(%ep, %pm, 1), shift_c_chk
shift_c_chk:
    %dc_pos = cmp_gt_s.i16 %diff_c, 0
    br %dc_pos, shift_c_do, aligned(%ep, %pm, %cm)
shift_c_do:
    %dc64 = zext.i64 %diff_c
    %c_sh = shr.i64 %cm, %dc64
    %one_c = const.i64 1
    %c_b = shl.i64 %one_c, %dc64
    %c_m = sub.i64 %c_b, 1
    %c_lost = and.i64 %cm, %c_m
    %c_nz = cmp_ne.i64 %c_lost, 0
    %c_st = zext.i64 %c_nz
    %c_al = or.i64 %c_sh, %c_st
    jmp aligned(%ep, %pm, %c_al)
shift_p:
    %diff_p = sub.i16 %ec_unb, %ep
    %dp_big = cmp_ge_s.i16 %diff_p, 63
    br %dp_big, aligned(%ec_unb, 1, %cm), shift_p_do
shift_p_do:
    %dp64 = zext.i64 %diff_p
    %p_sh = shr.i64 %pm, %dp64
    %one_p = const.i64 1
    %p_b = shl.i64 %one_p, %dp64
    %p_m = sub.i64 %p_b, 1
    %p_lost = and.i64 %pm, %p_m
    %p_nz = cmp_ne.i64 %p_lost, 0
    %p_st = zext.i64 %p_nz
    %p_al = or.i64 %p_sh, %p_st
    jmp aligned(%ec_unb, %p_al, %cm)
aligned (%er0: i16, %pal: i64, %cal: i64):
    %same_s = cmp_eq.i32 %sp, %sc
    br %same_s, do_add, cmp_eq_pc
do_add:
    %r_add = add.i64 %pal, %cal
    jmp have_r(%er0, %r_add, %sp)
cmp_eq_pc:
    %eq_pc = cmp_eq.i64 %pal, %cal
    br %eq_pc, ret_pos_zero, cmp_gt_pc
ret_pos_zero:
    %pz = const.f32 0.0
    ret %pz
cmp_gt_pc:
    %gt_pc = cmp_gt_u.i64 %pal, %cal
    %d_pc = sub.i64 %pal, %cal
    %d_cp = sub.i64 %cal, %pal
    %r_sub = select.i64 %gt_pc, %d_pc, %d_cp
    %sr_sub = select.i32 %gt_pc, %sp, %sc
    jmp have_r(%er0, %r_sub, %sr_sub)
have_r (%er1: i16, %r1: i64, %sr: i32):
    %b62 = const.i64 0x4000000000000000
    %t62 = and.i64 %r1, %b62
    %has62 = cmp_ne.i64 %t62, 0
    br %has62, renorm_ovf, norm_l(%er1, %r1)
renorm_ovf:
    %r_s1 = shr.i64 %r1, 1
    %r_b0 = and.i64 %r1, 1
    %r_ov = or.i64 %r_s1, %r_b0
    %er_ov = add.i16 %er1, 1
    jmp chk_sub(%er_ov, %r_ov)
norm_l (%er_l: i16, %r_l: i64):
    %b61 = const.i64 0x2000000000000000
    %t61 = and.i64 %r_l, %b61
    %n_done = cmp_ne.i64 %t61, 0
    br %n_done, chk_sub(%er_l, %r_l), norm_step
norm_step:
    %r_ln = shl.i64 %r_l, 1
    %er_ln = sub.i16 %er_l, 1
    jmp norm_l(%er_ln, %r_ln)
chk_sub (%er_f: i16, %r_f: i64):
    %ebias0 = add.i16 %er_f, 127
    %is_sub = cmp_le_s.i16 %ebias0, 0
    br %is_sub, sub_sh_chk, do_round(%ebias0, %r_f)
sub_sh_chk:
    %sh_sub = sub.i16 1, %ebias0
    %sh_big = cmp_ge_s.i16 %sh_sub, 63
    br %sh_big, do_round(0, 1), sub_sh_do
sub_sh_do:
    %sh64 = zext.i64 %sh_sub
    %rs = shr.i64 %r_f, %sh64
    %one_s = const.i64 1
    %sb_m = shl.i64 %one_s, %sh64
    %sm = sub.i64 %sb_m, 1
    %slost = and.i64 %r_f, %sm
    %snz = cmp_ne.i64 %slost, 0
    %sst = zext.i64 %snz
    %r_subf = or.i64 %rs, %sst
    jmp do_round(0, %r_subf)
do_round (%ebias: i16, %rr: i64):
    %sig64 = shr.i64 %rr, 38
    %sig0 = trunc.i32 %sig64
    %rem_m = const.i64 0x3FFFFFFFFF
    %rem = and.i64 %rr, %rem_m
    %half = const.i64 0x2000000000
    %gt_h = cmp_gt_u.i64 %rem, %half
    %eq_h = cmp_eq.i64 %rem, %half
    %s_lsb = and.i32 %sig0, 1
    %s_odd = cmp_ne.i32 %s_lsb, 0
    %tie = and.i8 %eq_h, %s_odd
    %rup = or.i8 %gt_h, %tie
    br %rup, inc_sig, pack(%ebias, %sig0)
inc_sig:
    %sig1 = add.i32 %sig0, 1
    %ebi_z = cmp_eq.i16 %ebias, 0
    br %ebi_z, inc_sub, inc_norm
inc_sub:
    %c_sub = cmp_eq.i32 %sig1, %imp
    br %c_sub, pack(1, 0), pack(0, %sig1)
inc_norm:
    %b24 = const.i32 0x1000000
    %c_norm = cmp_eq.i32 %sig1, %b24
    br %c_norm, inc_carry, pack(%ebias, %sig1)
inc_carry:
    %sig2 = shr.i32 %sig1, 1
    %eb1 = add.i16 %ebias, 1
    jmp pack(%eb1, %sig2)
pack (%ef: i16, %sigf: i32):
    %ovf_e = cmp_ge_s.i16 %ef, 255
    br %ovf_e, ret_ovf_inf, ret_norm
ret_ovf_inf:
    %sr_s1 = shl.i32 %sr, 31
    %ri = or.i32 %sr_s1, %inf_b
    %rif = bitcast.f32 %ri
    ret %rif
ret_norm:
    %sr_s2 = shl.i32 %sr, 31
    %ef32 = zext.i32 %ef
    %ef_s = shl.i32 %ef32, 23
    %mf = and.i32 %sigf, %mmask
    %r_se = or.i32 %sr_s2, %ef_s
    %r_all = or.i32 %r_se, %mf
    %res_f = bitcast.f32 %r_all
    ret %res_f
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
nloop (%i: i16, %g: f64):
    %done = cmp_ge_s.i16 %i, 8
    br %done, ndone, nstep
nstep:
    %q = fdiv.f64 %xw, %g
    %s = fadd.f64 %g, %q
    %hf = const.f64 0.5
    %gn = fmul.f64 %s, %hf
    %ni = add.i16 %i, 1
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
    %e_i = trunc.i16 %exp
    %unb = sub.i16 %e_i, 1023
    %lt0 = cmp_lt_s.i16 %unb, 0
    br %lt0, ret_sz, chk_big
ret_sz:
    %smask = const.i64 9223372036854775808
    %sb = and.i64 %b, %smask
    %sz = bitcast.f64 %sb
    ret %sz
chk_big:
    %ge52 = cmp_ge_s.i16 %unb, 52
    br %ge52, ret_x, mask_frac
ret_x:
    ret %x
mask_frac:
    %fb = sub.i16 52, %unb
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
    %e16 = trunc.i16 %em
    %exp = sub.i16 %e16, 1023
    %sm = const.i64 -9223372036854775808
    %sbit = and.i64 %u, %sm
    %ge52 = cmp_ge_s.i16 %exp, 52
    br %ge52, ret_x, chk_m1
ret_x:
    ret %x
chk_m1:
    %ltm1 = cmp_lt_s.i16 %exp, -1
    br %ltm1, ret_sz, chk_eqm1
ret_sz:
    %sf = bitcast.f64 %sbit
    ret %sf
chk_eqm1:
    %eqm1 = cmp_eq.i16 %exp, -1
    br %eqm1, ret_s1, normal
ret_s1:
    %p1 = const.i64 4607182418800017408
    %s1 = or.i64 %sbit, %p1
    %s1f = bitcast.f64 %s1
    ret %s1f
normal:
    %sh = sub.i16 52, %exp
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
    %o0 = load.i64 %p, align 2
    %p8 = ptr_add.i16 %p, 8
    %o1 = load.i64 %p8, align 2
    %v0 = load.i64 %val, align 2
    %val8 = ptr_add.i16 %val, 8
    %v1 = load.i64 %val8, align 2
    store.i64 %o0, %out, align 2
    %out8 = ptr_add.i16 %out, 8
    store.i64 %o1, %out8, align 2
    %op16 = trunc.i16 %op
    switch.i16 %op16, done(%o0, %o1)
        .case 0, op_add
        .case 1, op_sub
        .case 2, op_and
        .case 3, op_or
        .case 4, op_xor
        .case 5, op_xchg
    .endswitch
op_add:
    %a0 = add.i64 %o0, %v0
    %c0 = cmp_lt_u.i64 %a0, %o0
    %c64 = zext.i64 %c0
    %a1a = add.i64 %o1, %v1
    %a1 = add.i64 %a1a, %c64
    jmp done(%a0, %a1)
op_sub:
    %s0 = sub.i64 %o0, %v0
    %b0 = cmp_lt_u.i64 %o0, %v0
    %b64 = zext.i64 %b0
    %s1a = sub.i64 %o1, %v1
    %s1 = sub.i64 %s1a, %b64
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
    store.i64 %w0, %p, align 2
    store.i64 %w1, %p8, align 2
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
