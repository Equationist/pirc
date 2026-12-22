; Copyright (c) 2026 Ummon Karpe
; SPDX-License-Identifier: MIT
;
; Freestanding PIR runtime library for bare-metal STMicroelectronics STM8 (stm8-unknown-elf),
; compiled directly by pirc itself!

.target "stm8-unknown-elf"

.tls weak @__pir_exc_head, ptr, align 2
    .ptr null
.enddata
.data @__heap_buf, array(2048, i8), align 2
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

.proc extern @__pir_stm8_halt () : void, cc "c", noreturn

.proc extern @__pir_longjmp (%jb: ptr, %val: i16) : void, cc "c", noreturn

; STM8S208 UART1 stdout (SR=0x5230 bit 7 TXE, DR=0x5231)
.proc export @__pir_stm8_putc (%ch: i16) : void, cc "c", nounwind
entry:
    %srp = inttoptr.ptr 21040
    %drp = inttoptr.ptr 21041
    %b = trunc.i8 %ch
    store.i8 %b, %drp, align 1 [volatile]
    jmp wait
wait:
    %sr = load.i8 %srp, align 1 [volatile]
    %rdy = and.i8 %sr, 128
    %ok = cmp_ne.i8 %rdy, 0
    br %ok, done, wait
done:
    ret
.endproc

; STM8S208 UART3 exit code (SR=0x5240 bit 6 TC, DR=0x5241) + break halt
.proc export @__pir_stm8_exit (%code: i16) : void, cc "c", noreturn
entry:
    %u1sr = inttoptr.ptr 21040
    jmp wait_u1
wait_u1:
    %s1 = load.i8 %u1sr, align 1 [volatile]
    %tc1 = and.i8 %s1, 64
    %ok1 = cmp_ne.i8 %tc1, 0
    br %ok1, send_ec, wait_u1
send_ec:
    %srp = inttoptr.ptr 21056
    %drp = inttoptr.ptr 21057
    %b = trunc.i8 %code
    store.i8 %b, %drp, align 1 [volatile]
    jmp wait_u3
wait_u3:
    %sr = load.i8 %srp, align 1 [volatile]
    %tc = and.i8 %sr, 64
    %ok = cmp_ne.i8 %tc, 0
    br %ok, halt_now, wait_u3
halt_now:
    call @__pir_stm8_halt()
    trap
.endproc

.proc export @__pir_stm8_trap () : void, cc "c", noreturn
entry:
    call @__pir_stm8_exit(132)
    trap
.endproc

; Hardware-DIVW 16-bit signed/unsigned div/mod helpers
.proc export @__udivhi3 (%a: i16, %b: i16) : i16, cc "c", nounwind
entry:
    %q = div_u.i16 %a, %b [unsafe]
    ret %q
.endproc

.proc export @__umodhi3 (%a: i16, %b: i16) : i16, cc "c", nounwind
entry:
    %r = rem_u.i16 %a, %b [unsafe]
    ret %r
.endproc

.proc export @__divhi3 (%a: i16, %b: i16) : i16, cc "c", nounwind
entry:
    %na = cmp_lt_s.i16 %a, 0
    %nb = cmp_lt_s.i16 %b, 0
    %ma = sub.i16 0, %a
    %mb = sub.i16 0, %b
    %ua = select.i16 %na, %ma, %a
    %ub = select.i16 %nb, %mb, %b
    %q = div_u.i16 %ua, %ub [unsafe]
    %neg = xor.i8 %na, %nb
    %nq = sub.i16 0, %q
    %res = select.i16 %neg, %nq, %q
    ret %res
.endproc

.proc export @__modhi3 (%a: i16, %b: i16) : i16, cc "c", nounwind
entry:
    %na = cmp_lt_s.i16 %a, 0
    %nb = cmp_lt_s.i16 %b, 0
    %ma = sub.i16 0, %a
    %mb = sub.i16 0, %b
    %ua = select.i16 %na, %ma, %a
    %ub = select.i16 %nb, %mb, %b
    %r = rem_u.i16 %ua, %ub [unsafe]
    %nr = sub.i16 0, %r
    %res = select.i16 %na, %nr, %r
    ret %res
.endproc

.proc @_u32_divmod (%a: i32, %b: i32, %q_out: ptr, %r_out: ptr) : void, nounwind
entry:
    jmp loop(31, 0, 0)
loop (%bit: i16, %q: i32, %r: i32):
    %done = cmp_lt_s.i16 %bit, 0
    br %done, finish, body
body:
    %r1 = shl.i32 %r, 1
    %b32 = zext.i32 %bit
    %sh = shr.i32 %a, %b32
    %abit = and.i32 %sh, 1
    %r2 = or.i32 %r1, %abit
    %ge = cmp_ge_u.i32 %r2, %b
    br %ge, sub_b, next(%q, %r2)
sub_b:
    %r3 = sub.i32 %r2, %b
    %one = const.i32 1
    %bitm = shl.i32 %one, %b32
    %q2 = or.i32 %q, %bitm
    jmp next(%q2, %r3)
next (%qn: i32, %rn: i32):
    %nb = sub.i16 %bit, 1
    jmp loop(%nb, %qn, %rn)
finish:
    store.i32 %q, %q_out, align 2
    store.i32 %r, %r_out, align 2
    ret
.endproc

.proc export @__udivsi3 (%a: i32, %b: i32) : i32, cc "c", nounwind
entry:
    %qp = alloca i32, align 2
    %rp = alloca i32, align 2
    call @_u32_divmod(%a, %b, %qp, %rp)
    %q = load.i32 %qp, align 2
    ret %q
.endproc

.proc export @__umodsi3 (%a: i32, %b: i32) : i32, cc "c", nounwind
entry:
    %qp = alloca i32, align 2
    %rp = alloca i32, align 2
    call @_u32_divmod(%a, %b, %qp, %rp)
    %r = load.i32 %rp, align 2
    ret %r
.endproc

.proc export @__divsi3 (%a: i32, %b: i32) : i32, cc "c", nounwind
entry:
    %na = cmp_lt_s.i32 %a, 0
    %nb = cmp_lt_s.i32 %b, 0
    %z0 = const.i32 0
    %ma = sub.i32 %z0, %a
    %mb = sub.i32 %z0, %b
    %ua = select.i32 %na, %ma, %a
    %ub = select.i32 %nb, %mb, %b
    %qp = alloca i32, align 2
    %rp = alloca i32, align 2
    call @_u32_divmod(%ua, %ub, %qp, %rp)
    %q = load.i32 %qp, align 2
    %neg = xor.i8 %na, %nb
    %nq = sub.i32 %z0, %q
    %res = select.i32 %neg, %nq, %q
    ret %res
.endproc

.proc export @__modsi3 (%a: i32, %b: i32) : i32, cc "c", nounwind
entry:
    %na = cmp_lt_s.i32 %a, 0
    %nb = cmp_lt_s.i32 %b, 0
    %z0 = const.i32 0
    %ma = sub.i32 %z0, %a
    %mb = sub.i32 %z0, %b
    %ua = select.i32 %na, %ma, %a
    %ub = select.i32 %nb, %mb, %b
    %qp = alloca i32, align 2
    %rp = alloca i32, align 2
    call @_u32_divmod(%ua, %ub, %qp, %rp)
    %r = load.i32 %rp, align 2
    %nr = sub.i32 %z0, %r
    %res = select.i32 %na, %nr, %r
    ret %res
.endproc

.proc export @__mulsi3 (%a: i32, %b: i32) : i32, cc "c", nounwind
entry:
    %p = mul.i32 %a, %b
    ret %p
.endproc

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

.proc export @__muldi3 (%a: i64, %b: i64) : i64, cc "c", nounwind
entry:
    %p = mul.i64 %a, %b
    ret %p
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
    %ncy = cmp_ne.i64 %res_lo0, 0
    %ncy64 = zext.i64 %ncy
    %nhi0 = sub.i64 %z0, %res_hi0
    %nhi = sub.i64 %nhi0, %ncy64
    %res_lo = select.i64 %rneg, %nlo, %res_lo0
    %res_hi = select.i64 %rneg, %nhi, %res_hi0
    store.i64 %res_hi, %out, align 2
    %out_lo = ptr_add.i16 %out, 8
    store.i64 %res_lo, %out_lo, align 2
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
    store.i16 %hi, %p, align 2
    %p2 = ptr_add.i16 %p, 2
    store.i16 %lo, %p2, align 2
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
    store.i32 %old, %out, align 2
    %el32 = zext.i32 %elo
    %eh32 = zext.i32 %ehi
    %eh_s = shl.i32 %eh32, 16
    %exp = or.i32 %eh_s, %el32
    %eq = cmp_eq.i32 %old, %exp
    br %eq, ok, fail
ok:
    %nl32 = zext.i32 %nlo
    %nh32 = zext.i32 %nhi
    %nh_s = shl.i32 %nh32, 16
    %nv = or.i32 %nh_s, %nl32
    store.i32 %nv, %p, align 2
    ret 1
fail:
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
    store.i32 %hi, %p, align 2
    %p4 = ptr_add.i16 %p, 4
    store.i32 %lo, %p4, align 2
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
    store.i64 %old, %out, align 2
    %el64 = zext.i64 %elo
    %eh64 = zext.i64 %ehi
    %eh_s = shl.i64 %eh64, 32
    %exp = or.i64 %eh_s, %el64
    %eq = cmp_eq.i64 %old, %exp
    br %eq, ok, fail
ok:
    %nl64 = zext.i64 %nlo
    %nh64 = zext.i64 %nhi
    %nh_s = shl.i64 %nh64, 32
    %nv = or.i64 %nh_s, %nl64
    store.i64 %nv, %p, align 2
    ret 1
fail:
    ret 0
.endproc

.proc export @__pir_atomic_load_16 (%p: ptr, %out: ptr, %ord: i32) : void, cc "c", nounwind
entry:
    %lo = load.i64 %p, align 2
    %p8 = ptr_add.i16 %p, 8
    %hi = load.i64 %p8, align 2
    store.i64 %lo, %out, align 2
    %o8 = ptr_add.i16 %out, 8
    store.i64 %hi, %o8, align 2
    ret
.endproc

.proc export @__pir_atomic_store_16 (%p: ptr, %val: ptr, %ord: i32) : void, cc "c", nounwind
entry:
    %lo = load.i64 %val, align 2
    %v8 = ptr_add.i16 %val, 8
    %hi = load.i64 %v8, align 2
    store.i64 %lo, %p, align 2
    %p8 = ptr_add.i16 %p, 8
    store.i64 %hi, %p8, align 2
    ret
.endproc

.proc export @__pir_atomic_rmw_16 (%op: i32, %p: ptr, %val: ptr, %out: ptr, %ord: i32) : void, cc "c", nounwind
entry:
    %ohi = load.i64 %p, align 2
    %p8 = ptr_add.i16 %p, 8
    %olo = load.i64 %p8, align 2
    %vhi = load.i64 %val, align 2
    %v8 = ptr_add.i16 %val, 8
    %vlo = load.i64 %v8, align 2
    store.i64 %ohi, %out, align 2
    %o8 = ptr_add.i16 %out, 8
    store.i64 %olo, %o8, align 2
    %op16 = trunc.i16 %op
    switch.i16 %op16, done(%olo, %ohi)
        .case 0, do_add
        .case 1, do_sub
        .case 2, do_and
        .case 3, do_or
        .case 4, do_xor
        .case 5, do_xchg
    .endswitch
do_add:
    %alo = add.i64 %olo, %vlo
    %acy = cmp_lt_u.i64 %alo, %olo
    %ac64 = zext.i64 %acy
    %ahi0 = add.i64 %ohi, %vhi
    %ahi = add.i64 %ahi0, %ac64
    jmp done(%alo, %ahi)
do_sub:
    %slo = sub.i64 %olo, %vlo
    %sbw = cmp_lt_u.i64 %olo, %vlo
    %sb64 = zext.i64 %sbw
    %shi0 = sub.i64 %ohi, %vhi
    %shi = sub.i64 %shi0, %sb64
    jmp done(%slo, %shi)
do_and:
    %nlo0 = and.i64 %olo, %vlo
    %nhi0 = and.i64 %ohi, %vhi
    jmp done(%nlo0, %nhi0)
do_or:
    %nlo1 = or.i64 %olo, %vlo
    %nhi1 = or.i64 %ohi, %vhi
    jmp done(%nlo1, %nhi1)
do_xor:
    %nlo2 = xor.i64 %olo, %vlo
    %nhi2 = xor.i64 %ohi, %vhi
    jmp done(%nlo2, %nhi2)
do_xchg:
    jmp done(%vlo, %vhi)
done (%rlo: i64, %rhi: i64):
    store.i64 %rhi, %p, align 2
    store.i64 %rlo, %p8, align 2
    ret
.endproc

.proc export @__pir_atomic_cmpxchg_16 (%p: ptr, %exp: ptr, %des: ptr, %out: ptr, %so: i32, %fo: i32) : i8, cc "c", nounwind
entry:
    %ohi = load.i64 %p, align 2
    %p8 = ptr_add.i16 %p, 8
    %olo = load.i64 %p8, align 2
    store.i64 %ohi, %out, align 2
    %o8 = ptr_add.i16 %out, 8
    store.i64 %olo, %o8, align 2
    %ehi = load.i64 %exp, align 2
    %e8 = ptr_add.i16 %exp, 8
    %elo = load.i64 %e8, align 2
    %eq0 = cmp_eq.i64 %olo, %elo
    %eq1 = cmp_eq.i64 %ohi, %ehi
    %eq = and.i8 %eq0, %eq1
    br %eq, ok, fail
ok:
    %dhi = load.i64 %des, align 2
    %d8 = ptr_add.i16 %des, 8
    %dlo = load.i64 %d8, align 2
    store.i64 %dhi, %p, align 2
    store.i64 %dlo, %p8, align 2
    ret 1
fail:
    ret 0
.endproc

.proc export @__pir_unwind_resume (%exn: ptr) : void, cc "c", noreturn
entry:
    %hp = addr @__pir_exc_head
    %frame = load.ptr %hp, align 2
    %fi = ptrtoint.i16 %frame
    %z = cmp_eq.i16 %fi, 0
    br %z, no_frame, unwind
no_frame:
    call @__pir_stm8_exit(134)
    trap
unwind:
    %prev = load.ptr %frame, align 2
    store.ptr %prev, %hp, align 2
    %ep = ptr_add.i16 %frame, 2
    store.ptr %exn, %ep, align 2
    %jb = ptr_add.i16 %frame, 4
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
    %v = load.i8 %sp, align 1
    store.i8 %v, %dp, align 1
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
    %fd = cmp_ge_u.i16 %i, %n
    br %fd, exit, fbody
fbody:
    %sp = ptr_add.i16 %src, %i
    %dp = ptr_add.i16 %dst, %i
    %v = load.i8 %sp, align 1
    store.i8 %v, %dp, align 1
    %ni = add.i16 %i, 1
    jmp floop(%ni)
bloop (%k: i16):
    %bd = cmp_eq.i16 %k, 0
    br %bd, exit, bbody
bbody:
    %k1 = sub.i16 %k, 1
    %sp2 = ptr_add.i16 %src, %k1
    %dp2 = ptr_add.i16 %dst, %k1
    %v2 = load.i8 %sp2, align 1
    store.i8 %v2, %dp2, align 1
    jmp bloop(%k1)
exit:
    ret %dst
.endproc

.proc export @memset (%dst: ptr, %c: i16, %n: i16) : ptr, cc "c", nounwind
entry:
    %b = trunc.i8 %c
    jmp loop(0)
loop (%i: i16):
    %done = cmp_ge_u.i16 %i, %n
    br %done, exit, body
body:
    %dp = ptr_add.i16 %dst, %i
    store.i8 %b, %dp, align 1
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
    br %z, done, next
next:
    %ni = add.i16 %i, 1
    jmp loop(%ni)
done:
    ret %i
.endproc

.proc export @malloc (%sz: i16) : ptr, cc "c", nounwind
entry:
    %z = cmp_eq.i16 %sz, 0
    %sz1 = select.i16 %z, 1, %sz
    %too_big = cmp_gt_u.i16 %sz1, 2046
    br %too_big, null_ret, chk_fit
chk_fit:
    %a1 = add.i16 %sz1, 1
    %aln = and.i16 %a1, -2
    %cp = addr @_heap_cur
    %cur = load.i16 %cp, align 2
    %hdr = add.i16 %cur, 2
    %end = add.i16 %hdr, %aln
    %oom = cmp_gt_u.i16 %end, 2048
    br %oom, null_ret, ok
null_ret:
    %np = inttoptr.ptr 0
    ret %np
ok:
    %hb = addr @__heap_buf
    %hp = ptr_add.i16 %hb, %cur
    store.i16 %aln, %hp, align 2
    store.i16 %end, %cp, align 2
    %rp = ptr_add.i16 %hb, %hdr
    ret %rp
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
    %np = inttoptr.ptr 0
    ret %np
do_mul:
    %prod = mul.i16 %n, %sz
    jmp do_alloc(%prod)
do_alloc (%tot: i16):
    %p = call @malloc(%tot)
    %pi = ptrtoint.i16 %p
    %is0 = cmp_eq.i16 %pi, 0
    br %is0, done, zero
zero:
    call @memset(%p, 0, %tot)
    jmp done
done:
    ret %p
.endproc

.proc export @realloc (%p: ptr, %sz: i16) : ptr, cc "c", nounwind
entry:
    %pi = ptrtoint.i16 %p
    %is0 = cmp_eq.i16 %pi, 0
    br %is0, do_malloc, check_sz
do_malloc:
    %m = call @malloc(%sz)
    ret %m
check_sz:
    %sz0 = cmp_eq.i16 %sz, 0
    br %sz0, ret_null, grow
ret_null:
    %np = inttoptr.ptr 0
    ret %np
grow:
    %hp = ptr_add.i16 %p, -2
    %oldsz = load.i16 %hp, align 2
    %np2 = call @malloc(%sz)
    %np2i = ptrtoint.i16 %np2
    %fail = cmp_eq.i16 %np2i, 0
    br %fail, ret_null, copy
copy:
    %lt = cmp_lt_u.i16 %oldsz, %sz
    %cpn = select.i16 %lt, %oldsz, %sz
    call @memcpy(%np2, %p, %cpn)
    ret %np2
.endproc

.proc export @free (%p: ptr) : void, cc "c", nounwind
entry:
    ret
.endproc

.proc export @putchar (%c: i32) : i32, cc "c", nounwind
entry:
    %b = and.i32 %c, 255
    %b16 = trunc.i16 %b
    call @__pir_stm8_putc(%b16)
    ret %b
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
    call @__pir_stm8_putc(%c16)
    %ni = add.i16 %i, 1
    jmp loop(%ni)
nl:
    call @__pir_stm8_putc(10)
    %tot16 = add.i16 %i, 1
    %tot32 = zext.i32 %tot16
    ret %tot32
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
    call @__pir_stm8_putc(%c16)
    %ni = add.i16 %i, 1
    jmp loop(%ni)
done:
    ret %i
.endproc

.proc @_print_uint (%v: i64, %base: i64, %upper: i16, %minw: i16, %zpad: i16) : i16, nounwind
entry:
    %buf = alloca array(32, i8), align 2
    %qp = alloca i64, align 2
    %rp = alloca i64, align 2
    %is_hi = cmp_ne.i16 %upper, 0
    %hi_p = addr @_hex_hi
    %lo_p = addr @_hex_lo
    %digs = select.ptr %is_hi, %hi_p, %lo_p
    %z = cmp_eq.i64 %v, 0
    br %z, zero_d, dloop(%v, 0)
zero_d:
    store.i8 48, %buf, align 1
    jmp pad_chk(1)
dloop (%cur: i64, %n: i16):
    %done = cmp_eq.i64 %cur, 0
    br %done, pad_chk(%n), dbody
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
pad_chk (%ndig: i16):
    %need = sub.i16 %minw, %ndig
    %zp = cmp_ne.i16 %zpad, 0
    %pch = select.i16 %zp, 48, 32
    jmp pad_lp(%need, 0)
pad_lp (%rem: i16, %pemit: i16):
    %gt0 = cmp_gt_s.i16 %rem, 0
    br %gt0, pad_b, ploop(%ndig, %pemit)
pad_b:
    call @__pir_stm8_putc(%pch)
    %r1 = sub.i16 %rem, 1
    %pe1 = add.i16 %pemit, 1
    jmp pad_lp(%r1, %pe1)
ploop (%k: i16, %pout: i16):
    %pdone = cmp_eq.i16 %k, 0
    br %pdone, ret_n, pbody
pbody:
    %k1 = sub.i16 %k, 1
    %bp2 = ptr_add.i16 %buf, %k1
    %ch2 = load.i8 %bp2, align 1
    %ch16 = zext.i16 %ch2
    call @__pir_stm8_putc(%ch16)
    jmp ploop(%k1, %pout)
ret_n:
    %tot = add.i16 %ndig, %pout
    ret %tot
.endproc

.proc @_print_double (%v0: f64, %prec0: i16) : i16, nounwind
entry:
    %bits = bitcast.i64 %v0
    %sgn64 = shr.i64 %bits, 63
    %sgn = trunc.i16 %sgn64
    %exp64 = shr.i64 %bits, 52
    %expm = and.i64 %exp64, 2047
    %exp = trunc.i16 %expm
    %fmask = const.i64 4503599627370495
    %frac = and.i64 %bits, %fmask
    %is_sp = cmp_eq.i16 %exp, 2047
    br %is_sp, special, chk_sign
special:
    %fnz = cmp_ne.i64 %frac, 0
    br %fnz, p_nan, sp_inf
p_nan:
    %sn = addr @_str_nan
    %nn = call @_print_str(%sn)
    ret %nn
sp_inf:
    %sneg = cmp_ne.i16 %sgn, 0
    br %sneg, sp_neg_inf, p_inf(0)
sp_neg_inf:
    call @__pir_stm8_putc(45)
    jmp p_inf(1)
chk_sign:
    %is_neg = cmp_ne.i16 %sgn, 0
    br %is_neg, do_neg, do_num(0)
do_neg:
    call @__pir_stm8_putc(45)
    jmp do_num(1)
p_inf (%n_inf: i16):
    %si = addr @_str_inf
    %ni = call @_print_str(%si)
    %ti = add.i16 %n_inf, %ni
    ret %ti
do_num (%n0: i16):
    %p_neg = cmp_lt_s.i16 %prec0, 0
    %p1 = select.i16 %p_neg, 6, %prec0
    %p_hi = cmp_gt_s.i16 %p1, 9
    %prec = select.i16 %p_hi, 9, %p1
    jmp sloop(0, 1)
sloop (%si2: i16, %sc: i32):
    %sdone = cmp_ge_s.i16 %si2, %prec
    br %sdone, decode(%sc, %exp, %frac, -1), sbody
sbody:
    %sc2 = mul.i32 %sc, 10
    %si3 = add.i16 %si2, 1
    jmp sloop(%si3, %sc2)
decode (%iscale: i32, %dexp: i16, %dfrac: i64, %sci_e0: i16):
    %is_z = cmp_eq.i16 %dexp, 0
    br %is_z, fmt(%iscale, 0, 0, %sci_e0), non_zero
non_zero:
    %e = sub.i16 %dexp, 1023
    %ge64 = cmp_ge_s.i16 %e, 64
    br %ge64, do_sci, has_e
do_sci:
    %abs_mask = const.i64 9223372036854775807
    %abits = and.i64 %bits, %abs_mask
    %av = bitcast.f64 %abits
    jmp sci16(%av, 0)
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
    br %g1, sci1_s, sci_done
sci1_s:
    %vs1n = fdiv.f64 %vs1, %k10
    %se1n = add.i16 %se1, 1
    jmp sci1(%vs1n, %se1n)
sci_done:
    %sbits = bitcast.i64 %vs1
    %sexp64 = shr.i64 %sbits, 52
    %sexpm = and.i64 %sexp64, 2047
    %sexp = trunc.i16 %sexpm
    %sfrac = and.i64 %sbits, %fmask
    jmp decode(%iscale, %sexp, %sfrac, %se1)
has_e:
    %imp = const.i64 4503599627370496
    %mant = or.i64 %dfrac, %imp
    %eneg = cmp_lt_s.i16 %e, 0
    br %eneg, e_neg, chk_e52
chk_e52:
    %ge52 = cmp_ge_s.i16 %e, 52
    br %ge52, e_hi, e_pos
e_hi:
    %sh_l = sub.i16 %e, 52
    %shl64 = zext.i64 %sh_l
    %ip64h = shl.i64 %mant, %shl64
    jmp fmt(%iscale, %ip64h, 0, %sci_e0)
e_pos:
    %sh_i = sub.i16 52, %e
    %shi64 = zext.i64 %sh_i
    %ip64p = shr.i64 %mant, %shi64
    %e64 = zext.i64 %e
    %msh = shl.i64 %mant, %e64
    %mf = and.i64 %msh, %fmask
    %fb64p = shr.i64 %mf, 20
    %fbp = trunc.i32 %fb64p
    jmp fmt(%iscale, %ip64p, %fbp, %sci_e0)
e_neg:
    %sh_n = sub.i16 0, %e
    %too_s = cmp_gt_s.i16 %sh_n, 33
    br %too_s, fmt(%iscale, 0, 0, %sci_e0), e_neg_ok
e_neg_ok:
    %sh_t = add.i16 %sh_n, 20
    %sht64 = zext.i64 %sh_t
    %fb64n = shr.i64 %mant, %sht64
    %fbn = trunc.i32 %fb64n
    jmp fmt(%iscale, 0, %fbn, %sci_e0)
fmt (%isc: i32, %ipart0: i64, %fbin: i32, %fsci_e0: i16):
    %fb64 = zext.i64 %fbin
    %sc64 = zext.i64 %isc
    %prod = mul.i64 %fb64, %sc64
    %half = const.i64 2147483648
    %prod_r = add.i64 %prod, %half
    %fp64 = shr.i64 %prod_r, 32
    %fpart0 = trunc.i32 %fp64
    %ovf = cmp_ge_u.i32 %fpart0, %isc
    %fpart_ov = sub.i32 %fpart0, %isc
    %ipart_ov = add.i64 %ipart0, 1
    %fpart1 = select.i32 %ovf, %fpart_ov, %fpart0
    %ipart1 = select.i64 %ovf, %ipart_ov, %ipart0
    %is_sci = cmp_ge_s.i16 %fsci_e0, 0
    %ip_ge10 = cmp_ge_u.i64 %ipart1, 10
    %sci_ov = and.i8 %is_sci, %ip_ge10
    %one64 = const.i64 1
    %ipart = select.i64 %sci_ov, %one64, %ipart1
    %fpart = select.i32 %sci_ov, 0, %fpart1
    %sci_e1 = add.i16 %fsci_e0, 1
    %sci_e = select.i16 %sci_ov, %sci_e1, %fsci_e0
    %n1 = call @_print_uint(%ipart, 10, 0, 0, 0)
    %tot1 = add.i16 %n0, %n1
    %has_p = cmp_gt_s.i16 %prec, 0
    br %has_p, do_frac, chk_exp(%tot1)
do_frac:
    call @__pir_stm8_putc(46)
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
    call @__pir_stm8_putc(%c16)
    %pi2 = add.i16 %pi, 1
    jmp fprint(%pi2)
frac_end:
    %tot3 = add.i16 %tot2, %prec
    jmp chk_exp(%tot3)
chk_exp (%tot_e: i16):
    br %is_sci, emit_exp, done(%tot_e)
emit_exp:
    call @__pir_stm8_putc(101)
    call @__pir_stm8_putc(43)
    %se64 = zext.i64 %sci_e
    %ne = call @_print_uint(%se64, 10, 0, 2, 1)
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
    call @__pir_stm8_putc(%c16)
    %s1 = ptr_add.i16 %s, 1
    %t1 = add.i16 %tot, 1
    jmp loop(%s1, %t1)
spec_start:
    %s2 = ptr_add.i16 %s, 1
    %c2 = load.i8 %s2, align 1
    %is_p2 = cmp_eq.i8 %c2, 37
    br %is_p2, emit_pct, skip_flags(%s2, 0)
emit_pct:
    call @__pir_stm8_putc(37)
    %s3 = ptr_add.i16 %s2, 1
    %t2 = add.i16 %tot, 1
    jmp loop(%s3, %t2)
skip_flags (%sf: ptr, %zp0: i16):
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
    br %is_fl, sf_next, skip_width(%sf, %zp0, 0)
sf_next:
    %zp1 = select.i16 %f4, 1, %zp0
    %sf2 = ptr_add.i16 %sf, 1
    jmp skip_flags(%sf2, %zp1)
skip_width (%sw: ptr, %zpw: i16, %wid: i16):
    %cw = load.i8 %sw, align 1
    %ge0 = cmp_ge_u.i8 %cw, 48
    %le9 = cmp_le_u.i8 %cw, 57
    %isd = and.i8 %ge0, %le9
    br %isd, sw_next, check_dot(%sw, %zpw, %wid)
sw_next:
    %w10 = mul.i16 %wid, 10
    %cw16 = zext.i16 %cw
    %wd = sub.i16 %cw16, 48
    %wn = add.i16 %w10, %wd
    %sw2 = ptr_add.i16 %sw, 1
    jmp skip_width(%sw2, %zpw, %wn)
check_dot (%sd: ptr, %zpd: i16, %widd: i16):
    %cd = load.i8 %sd, align 1
    %is_dot = cmp_eq.i8 %cd, 46
    br %is_dot, dot_start, check_len(%sd, %zpd, %widd, -1)
dot_start:
    %sd1 = ptr_add.i16 %sd, 1
    jmp prec_loop(%sd1, 0)
prec_loop (%sp: ptr, %pr: i16):
    %cp = load.i8 %sp, align 1
    %pge = cmp_ge_u.i8 %cp, 48
    %ple = cmp_le_u.i8 %cp, 57
    %pisd = and.i8 %pge, %ple
    br %pisd, prec_step, check_len(%sp, %zpd, %widd, %pr)
prec_step:
    %pr10 = mul.i16 %pr, 10
    %cp16 = zext.i16 %cp
    %dv = sub.i16 %cp16, 48
    %prn = add.i16 %pr10, %dv
    %sp2 = ptr_add.i16 %sp, 1
    jmp prec_loop(%sp2, %prn)
check_len (%sl: ptr, %zpl: i16, %widl: i16, %prec_l: i16):
    %cl = load.i8 %sl, align 1
    %is_l = cmp_eq.i8 %cl, 108
    br %is_l, len_l1, dispatch(%sl, %zpl, %widl, %prec_l, 0)
len_l1:
    %sl1 = ptr_add.i16 %sl, 1
    %cl1 = load.i8 %sl1, align 1
    %is_ll1 = cmp_eq.i8 %cl1, 108
    br %is_ll1, len_l2, dispatch(%sl1, %zpl, %widl, %prec_l, 0)
len_l2:
    %sl2 = ptr_add.i16 %sl1, 1
    jmp dispatch(%sl2, %zpl, %widl, %prec_l, 1)
dispatch (%sc: ptr, %zp_d: i16, %wid_d: i16, %prec: i16, %is_ll: i16):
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
    call @__pir_stm8_putc(45)
    %z64 = const.i64 0
    %ab = sub.i64 %z64, %dv2
    %nd = call @_print_uint(%ab, 10, 0, %wid_d, %zp_d)
    %nt1 = add.i16 %tot, 1
    %nt2 = add.i16 %nt1, %nd
    jmp loop(%snext, %nt2)
d_pos:
    %np = call @_print_uint(%dv2, 10, 0, %wid_d, %zp_d)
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
    %nu = call @_print_uint(%uv, 10, 0, %wid_d, %zp_d)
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
    %nx = call @_print_uint(%xv, 16, %up, %wid_d, %zp_d)
    %ntx = add.i16 %tot, %nx
    jmp loop(%snext, %ntx)
fmt_f:
    %fv = va_arg.f64 %ap
    %nf = call @_print_double(%fv, %prec)
    %ntf = add.i16 %tot, %nf
    jmp loop(%snext, %ntf)
fmt_c:
    %cv = va_arg.i32 %ap
    %cb = and.i32 %cv, 255
    %cb16 = trunc.i16 %cb
    call @__pir_stm8_putc(%cb16)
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
    %f32 = zext.i32 %final
    ret %f32
.endproc

.proc export @exit (%code: i32) : void, cc "c", noreturn
entry:
    %c = and.i32 %code, 255
    %c16 = trunc.i16 %c
    call @__pir_stm8_exit(%c16)
    trap
.endproc

.proc export @abort () : void, cc "c", noreturn
entry:
    call @__pir_stm8_exit(132)
    trap
.endproc

.proc export @trunc (%x: f64) : f64, cc "c", nounwind
entry:
    %u = bitcast.i64 %x
    %es = shr.i64 %u, 52
    %em = and.i64 %es, 2047
    %e16 = trunc.i16 %em
    %exp = sub.i16 %e16, 1023
    %lt0 = cmp_lt_s.i16 %exp, 0
    br %lt0, ret_z, chk_hi
ret_z:
    %sm = const.i64 -9223372036854775808
    %z = and.i64 %u, %sm
    %zf = bitcast.f64 %z
    ret %zf
chk_hi:
    %ge52 = cmp_ge_s.i16 %exp, 52
    br %ge52, ret_x, mask_it
ret_x:
    ret %x
mask_it:
    %sh = sub.i16 52, %exp
    %sh64 = zext.i64 %sh
    %one = const.i64 1
    %unit = shl.i64 %one, %sh64
    %m = sub.i64 %unit, 1
    %all1 = const.i64 -1
    %nm = xor.i64 %m, %all1
    %r = and.i64 %u, %nm
    %rf = bitcast.f64 %r
    ret %rf
.endproc

.proc export @floor (%x: f64) : f64, cc "c", nounwind
entry:
    %u = bitcast.i64 %x
    %es = shr.i64 %u, 52
    %em = and.i64 %es, 2047
    %e16 = trunc.i16 %em
    %exp = sub.i16 %e16, 1023
    %s64 = shr.i64 %u, 63
    %neg = cmp_ne.i64 %s64, 0
    %ge52 = cmp_ge_s.i16 %exp, 52
    br %ge52, ret_x, chk_lt0
ret_x:
    ret %x
chk_lt0:
    %lt0 = cmp_lt_s.i16 %exp, 0
    br %lt0, small, normal
small:
    %abs_m = const.i64 9223372036854775807
    %au = and.i64 %u, %abs_m
    %iz = cmp_eq.i64 %au, 0
    br %iz, ret_x, sm_nz
sm_nz:
    %m1 = const.i64 -4616189618054758400
    %z0 = const.i64 0
    %ru = select.i64 %neg, %m1, %z0
    %rf = bitcast.f64 %ru
    ret %rf
normal:
    %sh = sub.i16 52, %exp
    %sh64 = zext.i64 %sh
    %one = const.i64 1
    %unit = shl.i64 %one, %sh64
    %m = sub.i64 %unit, 1
    %fr = and.i64 %u, %m
    %fz = cmp_eq.i64 %fr, 0
    br %fz, ret_x, do_fl
do_fl:
    %all1 = const.i64 -1
    %nm = xor.i64 %m, %all1
    %t = and.i64 %u, %nm
    %tu = add.i64 %t, %unit
    %ru2 = select.i64 %neg, %tu, %t
    %rf2 = bitcast.f64 %ru2
    ret %rf2
.endproc

.proc export @ceil (%x: f64) : f64, cc "c", nounwind
entry:
    %u = bitcast.i64 %x
    %es = shr.i64 %u, 52
    %em = and.i64 %es, 2047
    %e16 = trunc.i16 %em
    %exp = sub.i16 %e16, 1023
    %s64 = shr.i64 %u, 63
    %neg = cmp_ne.i64 %s64, 0
    %ge52 = cmp_ge_s.i16 %exp, 52
    br %ge52, ret_x, chk_lt0
ret_x:
    ret %x
chk_lt0:
    %lt0 = cmp_lt_s.i16 %exp, 0
    br %lt0, small, normal
small:
    %abs_m = const.i64 9223372036854775807
    %au = and.i64 %u, %abs_m
    %iz = cmp_eq.i64 %au, 0
    br %iz, ret_x, sm_nz
sm_nz:
    %mz = const.i64 -9223372036854775808
    %p1 = const.i64 4607182418800017408
    %ru = select.i64 %neg, %mz, %p1
    %rf = bitcast.f64 %ru
    ret %rf
normal:
    %sh = sub.i16 52, %exp
    %sh64 = zext.i64 %sh
    %one = const.i64 1
    %unit = shl.i64 %one, %sh64
    %m = sub.i64 %unit, 1
    %fr = and.i64 %u, %m
    %fz = cmp_eq.i64 %fr, 0
    br %fz, ret_x, do_cl
do_cl:
    %all1 = const.i64 -1
    %nm = xor.i64 %m, %all1
    %t = and.i64 %u, %nm
    %tu = add.i64 %t, %unit
    %ru2 = select.i64 %neg, %t, %tu
    %rf2 = bitcast.f64 %ru2
    ret %rf2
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

.proc export @sqrt (%x: f64) : f64, cc "c", nounwind
entry:
    %u = bitcast.i64 %x
    %abs_m = const.i64 9223372036854775807
    %au = and.i64 %u, %abs_m
    %iz = cmp_eq.i64 %au, 0
    br %iz, ret_x, chk_neg
ret_x:
    ret %x
chk_neg:
    %s64 = shr.i64 %u, 63
    %neg = cmp_ne.i64 %s64, 0
    br %neg, ret_nan, chk_sp
ret_nan:
    %qnan = const.i64 9221120237041090560
    %qnanf = bitcast.f64 %qnan
    ret %qnanf
chk_sp:
    %es = shr.i64 %u, 52
    %em = and.i64 %es, 2047
    %e16 = trunc.i16 %em
    %isp = cmp_eq.i16 %e16, 2047
    br %isp, ret_x, chk_sub
chk_sub:
    %is_sub = cmp_eq.i16 %e16, 0
    br %is_sub, scale_sub, init(%x, %u, %e16)
scale_sub:
    %up54 = const.f64 0x1p+54
    %xs = fmul.f64 %x, %up54
    %us = bitcast.i64 %xs
    %ess = shr.i64 %us, 52
    %ems = and.i64 %ess, 2047
    %es16 = trunc.i16 %ems
    jmp init(%xs, %us, %es16)
init (%xw: f64, %uw: i64, %ew: i16):
    %exp = sub.i16 %ew, 1023
    %eh = sar.i16 %exp, 1
    %ge = add.i16 %eh, 1023
    %ge64 = zext.i64 %ge
    %ges = shl.i64 %ge64, 52
    %fmk = const.i64 4503599627370495
    %fm = and.i64 %uw, %fmk
    %fmh = shr.i64 %fm, 1
    %g0 = or.i64 %ges, %fmh
    %gz = cmp_eq.i64 %g0, 0
    %onef = const.i64 4607182418800017408
    %g1 = select.i64 %gz, %onef, %g0
    %gf = bitcast.f64 %g1
    jmp loop(0, %gf)
loop (%i: i16, %g: f64):
    %done = cmp_ge_s.i16 %i, 8
    br %done, finish(%g), step
step:
    %q = fdiv.f64 %xw, %g
    %s = fadd.f64 %g, %q
    %half = const.f64 0.5
    %gn = fmul.f64 %half, %s
    %i1 = add.i16 %i, 1
    jmp loop(%i1, %gn)
finish (%res: f64):
    br %is_sub, unscale_sub, ret_res
unscale_sub:
    %dn27 = const.f64 0x1p-27
    %rs = fmul.f64 %res, %dn27
    ret %rs
ret_res:
    ret %res
.endproc

.proc @_mul64 (%a: i64, %b: i64) : i64, nounwind, noinline
entry:
    %p = mul.i64 %a, %b
    ret %p
.endproc

.proc @_shr192_sticky (%w: ptr, %sh: i16) : void, nounwind, noinline
entry:
    %le0 = cmp_le_s.i16 %sh, 0
    br %le0, done_ret, chk_big
done_ret:
    ret
chk_big:
    %big = cmp_ge_s.i16 %sh, 191
    br %big, all_sticky(0, 0), loop8(%sh, 0)
all_sticky (%ai: i16, %anz: i8):
    %ad = cmp_ge_s.i16 %ai, 24
    br %ad, all_done, all_step
all_step:
    %ap = ptr_add.i16 %w, %ai
    %ab = load.i8 %ap, align 1
    %anz1 = or.i8 %anz, %ab
    %z8 = const.i8 0
    store.i8 %z8, %ap, align 1
    %ai1 = add.i16 %ai, 1
    jmp all_sticky(%ai1, %anz1)
all_done:
    %isnz = cmp_ne.i8 %anz, 0
    store.i8 %isnz, %w, align 1
    ret
loop8 (%s: i16, %st: i8):
    %ge8 = cmp_ge_s.i16 %s, 8
    br %ge8, step8_start, loop1(%s, %st)
step8_start:
    %w0 = load.i8 %w, align 1
    %nz0 = cmp_ne.i8 %w0, 0
    %st1 = or.i8 %st, %nz0
    jmp step8_copy(0)
step8_copy (%ci: i16):
    %cd = cmp_ge_s.i16 %ci, 23
    br %cd, step8_end, step8_mv
step8_mv:
    %cp = ptr_add.i16 %w, %ci
    %ci1 = add.i16 %ci, 1
    %np = ptr_add.i16 %w, %ci1
    %nv = load.i8 %np, align 1
    store.i8 %nv, %cp, align 1
    jmp step8_copy(%ci1)
step8_end:
    %tp = ptr_add.i16 %w, 23
    %z8_2 = const.i8 0
    store.i8 %z8_2, %tp, align 1
    %s1 = sub.i16 %s, 8
    jmp loop8(%s1, %st1)
loop1 (%rem: i16, %bst: i8):
    %gt0 = cmp_gt_s.i16 %rem, 0
    br %gt0, step1_start, finish
step1_start:
    %b0 = load.i8 %w, align 1
    %lsb = and.i8 %b0, 1
    %bst1 = or.i8 %bst, %lsb
    jmp step1_loop(0)
step1_loop (%bi: i16):
    %bd = cmp_ge_s.i16 %bi, 23
    br %bd, step1_end, step1_mv
step1_mv:
    %bp = ptr_add.i16 %w, %bi
    %bi1 = add.i16 %bi, 1
    %bnp = ptr_add.i16 %w, %bi1
    %bv = load.i8 %bp, align 1
    %bnv = load.i8 %bnp, align 1
    %ba = shr.i8 %bv, 1
    %bb = shl.i8 %bnv, 7
    %brv = or.i8 %ba, %bb
    store.i8 %brv, %bp, align 1
    jmp step1_loop(%bi1)
step1_end:
    %btp = ptr_add.i16 %w, 23
    %btv = load.i8 %btp, align 1
    %btv1 = shr.i8 %btv, 1
    store.i8 %btv1, %btp, align 1
    %rem1 = sub.i16 %rem, 1
    jmp loop1(%rem1, %bst1)
finish:
    %f0 = load.i8 %w, align 1
    %r0 = or.i8 %f0, %bst
    store.i8 %r0, %w, align 1
    ret
.endproc

.proc @_shl192_n (%w: ptr, %n: i16) : void, nounwind, noinline
entry:
    jmp loop8(%n)
loop8 (%s: i16):
    %ge8 = cmp_ge_s.i16 %s, 8
    br %ge8, step8_copy(23), loop1(%s)
step8_copy (%ci: i16):
    %cd = cmp_le_s.i16 %ci, 0
    br %cd, step8_end, step8_mv
step8_mv:
    %cp = ptr_add.i16 %w, %ci
    %ci1 = sub.i16 %ci, 1
    %pp = ptr_add.i16 %w, %ci1
    %pv = load.i8 %pp, align 1
    store.i8 %pv, %cp, align 1
    jmp step8_copy(%ci1)
step8_end:
    %z8 = const.i8 0
    store.i8 %z8, %w, align 1
    %s1 = sub.i16 %s, 8
    jmp loop8(%s1)
loop1 (%rem: i16):
    %gt0 = cmp_gt_s.i16 %rem, 0
    br %gt0, step1_loop(23), done
step1_loop (%bi: i16):
    %bd = cmp_le_s.i16 %bi, 0
    br %bd, step1_end, step1_mv
step1_mv:
    %bp = ptr_add.i16 %w, %bi
    %bi1 = sub.i16 %bi, 1
    %bpp = ptr_add.i16 %w, %bi1
    %bv = load.i8 %bp, align 1
    %bpv = load.i8 %bpp, align 1
    %ba = shl.i8 %bv, 1
    %bb = shr.i8 %bpv, 7
    %brv = or.i8 %ba, %bb
    store.i8 %brv, %bp, align 1
    jmp step1_loop(%bi1)
step1_end:
    %bv0 = load.i8 %w, align 1
    %bv1 = shl.i8 %bv0, 1
    store.i8 %bv1, %w, align 1
    %rem1 = sub.i16 %rem, 1
    jmp loop1(%rem1)
done:
    ret
.endproc

.proc @_norm52 (%ep: ptr, %mp: ptr) : void, nounwind, noinline
entry:
    %e0 = load.i16 %ep, align 2
    %m0 = load.i64 %mp, align 2
    %imp = const.i64 0x10000000000000
    %ez = cmp_eq.i16 %e0, 0
    br %ez, sub_init, norm_set
norm_set:
    %mn = or.i64 %m0, %imp
    store.i64 %mn, %mp, align 2
    ret
sub_init:
    %one = const.i16 1
    store.i16 %one, %ep, align 2
    jmp loop
loop:
    %ml = load.i64 %mp, align 2
    %hi = and.i64 %ml, %imp
    %done = cmp_ne.i64 %hi, 0
    br %done, ret_blk, step
step:
    %m1 = shl.i64 %ml, 1
    store.i64 %m1, %mp, align 2
    %el = load.i16 %ep, align 2
    %e1 = sub.i16 %el, 1
    store.i16 %e1, %ep, align 2
    jmp loop
ret_blk:
    ret
.endproc

.proc @_shr64_sticky (%vp: ptr, %sh: i16) : void, nounwind, noinline
entry:
    %big = cmp_ge_s.i16 %sh, 63
    br %big, set_one, loop(%sh)
set_one:
    %v0 = load.i64 %vp, align 2
    %nz = cmp_ne.i64 %v0, 0
    %r1 = zext.i64 %nz
    store.i64 %r1, %vp, align 2
    ret
loop (%s: i16):
    %gt0 = cmp_gt_s.i16 %s, 0
    br %gt0, step, done
step:
    %c = load.i64 %vp, align 2
    %s1 = shr.i64 %c, 1
    %b0 = and.i64 %c, 1
    %cn = or.i64 %s1, %b0
    store.i64 %cn, %vp, align 2
    %sn = sub.i16 %s, 1
    jmp loop(%sn)
done:
    ret
.endproc

.proc @_norm23 (%ep: ptr, %mp: ptr) : void, nounwind, noinline
entry:
    %e0 = load.i16 %ep, align 2
    %m0 = load.i32 %mp, align 2
    %imp = const.i32 0x800000
    %ez = cmp_eq.i16 %e0, 0
    br %ez, sub_init, norm_set
norm_set:
    %mn = or.i32 %m0, %imp
    store.i32 %mn, %mp, align 2
    ret
sub_init:
    %one = const.i16 1
    store.i16 %one, %ep, align 2
    jmp loop
loop:
    %ml = load.i32 %mp, align 2
    %hi = and.i32 %ml, %imp
    %done = cmp_ne.i32 %hi, 0
    br %done, ret_blk, step
step:
    %m1 = shl.i32 %ml, 1
    store.i32 %m1, %mp, align 2
    %el = load.i16 %ep, align 2
    %e1 = sub.i16 %el, 1
    store.i16 %e1, %ep, align 2
    jmp loop
ret_blk:
    ret
.endproc

.proc export @fma (%a: f64, %b: f64, %c: f64) : f64, cc "c", nounwind
entry:
    %p = alloca array(24, i8), align 2
    %p2 = ptr_add.i16 %p, 16
    %p23 = ptr_add.i16 %p, 23
    %cv = alloca array(24, i8), align 2
    %cv1 = ptr_add.i16 %cv, 8
    %cv2 = ptr_add.i16 %cv, 16
    %ea_p = alloca i16, align 2
    %eb_p = alloca i16, align 2
    %ec_p = alloca i16, align 2
    %ma_p = alloca i64, align 2
    %mb_p = alloca i64, align 2
    %mc_p = alloca i64, align 2
    %au = bitcast.i64 %a
    %bu = bitcast.i64 %b
    %cu = bitcast.i64 %c
    %sa64 = shr.i64 %au, 63
    %sa = trunc.i8 %sa64
    %sb64 = shr.i64 %bu, 63
    %sb = trunc.i8 %sb64
    %sc64 = shr.i64 %cu, 63
    %sc = trunc.i8 %sc64
    %sp = xor.i8 %sa, %sb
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
    store.i16 %ea0, %ea_p, align 2
    store.i16 %eb0, %eb_p, align 2
    store.i16 %ec0, %ec_p, align 2
    store.i64 %ma0, %ma_p, align 2
    store.i64 %mb0, %mb_p, align 2
    store.i64 %mc0, %mc_p, align 2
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
    %qnan_b = const.i64 0x7FF8000000000000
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
    %sdiff = cmp_ne.i8 %sp, %sc
    %inf_cancel = and.i8 %ec_inf, %sdiff
    br %inf_cancel, ret_qnan, ret_sp_inf
ret_sp_inf:
    %sp64 = zext.i64 %sp
    %sp_s = shl.i64 %sp64, 63
    %inf_b1 = const.i64 0x7FF0000000000000
    %spi = or.i64 %sp_s, %inf_b1
    %spif = bitcast.f64 %spi
    ret %spif
chk_c_inf:
    br %ec_inf, ret_c, chk_ab_zero
ret_c:
    ret %c
chk_ab_zero:
    %ab_zero = or.i8 %a_zero, %b_zero
    br %ab_zero, handle_ab_zero, do_norm_ab
handle_ab_zero:
    br %c_zero, ret_zero_sign, ret_c
ret_zero_sign:
    %sz = and.i8 %sp, %sc
    %sz64 = zext.i64 %sz
    %szs = shl.i64 %sz64, 63
    %szf = bitcast.f64 %szs
    ret %szf
do_norm_ab:
    call @_norm52(%ea_p, %ma_p)
    call @_norm52(%eb_p, %mb_p)
    %z64 = const.i64 0
    %p1 = ptr_add.i16 %p, 8
    store.i64 %z64, %p, align 2
    store.i64 %z64, %p1, align 2
    store.i64 %z64, %p2, align 2
    jmp mul_i(0)
mul_i (%mi: i16):
    %mi_done = cmp_ge_s.i16 %mi, 7
    br %mi_done, mul_done, mul_i_body
mul_i_body:
    %mi_be = sub.i16 7, %mi
    %map = ptr_add.i16 %ma_p, %mi_be
    %aib = load.i8 %map, align 1
    %ai = zext.i16 %aib
    jmp mul_j(0, 0)
mul_j (%mj: i16, %mcar: i16):
    %mj_done = cmp_ge_s.i16 %mj, 7
    br %mj_done, mul_j_end, mul_j_body
mul_j_body:
    %mj_be = sub.i16 7, %mj
    %mbp = ptr_add.i16 %mb_p, %mj_be
    %bjb = load.i8 %mbp, align 1
    %bj = zext.i16 %bjb
    %ij0 = add.i16 %mi, %mj
    %idx = add.i16 %ij0, 8
    %pp = ptr_add.i16 %p, %idx
    %pcur = load.i8 %pp, align 1
    %pcur16 = zext.i16 %pcur
    %abp = mul.i16 %ai, %bj
    %s0 = add.i16 %abp, %pcur16
    %s1 = add.i16 %s0, %mcar
    %s1_lo = trunc.i8 %s1
    store.i8 %s1_lo, %pp, align 1
    %mcar1 = shr.i16 %s1, 8
    %mj1 = add.i16 %mj, 1
    jmp mul_j(%mj1, %mcar1)
mul_j_end:
    %cidx = add.i16 %mi, 15
    %cp = ptr_add.i16 %p, %cidx
    %mcar8 = trunc.i8 %mcar
    store.i8 %mcar8, %cp, align 1
    %mi1 = add.i16 %mi, 1
    jmp mul_i(%mi1)
mul_done:
    %ea = load.i16 %ea_p, align 2
    %eb = load.i16 %eb_p, align 2
    %ep_a = sub.i16 %ea, 1023
    %ep_b = sub.i16 %eb, 1023
    %ep0 = add.i16 %ep_a, %ep_b
    %p21p = ptr_add.i16 %p, 21
    %p21v = load.i8 %p21p, align 1
    %hi_bit = and.i8 %p21v, 2
    %has41 = cmp_ne.i8 %hi_bit, 0
    %ep_h = add.i16 %ep0, 1
    %ep = select.i16 %has41, %ep_h, %ep0
    %sh_p = select.i16 %has41, 20, 21
    call @_shl192_n(%p, %sh_p)
    br %c_zero, have_r(%ep, %sp), align_c
align_c:
    call @_norm52(%ec_p, %mc_p)
    %ec = load.i16 %ec_p, align 2
    %mc = load.i64 %mc_p, align 2
    %ec_unb = sub.i16 %ec, 1023
    store.i64 %z64, %cv, align 2
    store.i64 %z64, %cv1, align 2
    %mc_le = bswap.i64 %mc
    store.i64 %mc_le, %cv2, align 2
    call @_shl192_n(%cv, 9)
    %ep_ge = cmp_ge_s.i16 %ep, %ec_unb
    br %ep_ge, shift_c, shift_p
shift_c:
    %diff_c = sub.i16 %ep, %ec_unb
    call @_shr192_sticky(%cv, %diff_c)
    jmp aligned(%ep)
shift_p:
    %diff_p = sub.i16 %ec_unb, %ep
    call @_shr192_sticky(%p, %diff_p)
    jmp aligned(%ec_unb)
aligned (%er0: i16):
    %same_s = cmp_eq.i8 %sp, %sc
    br %same_s, add_loop(0, 0), cmp_loop(23)
add_loop (%adi: i16, %acar: i16):
    %adone = cmp_ge_s.i16 %adi, 24
    br %adone, have_r(%er0, %sp), add_step
add_step:
    %ap = ptr_add.i16 %p, %adi
    %ac = ptr_add.i16 %cv, %adi
    %av = load.i8 %ap, align 1
    %bv = load.i8 %ac, align 1
    %av16 = zext.i16 %av
    %bv16 = zext.i16 %bv
    %sum0 = add.i16 %av16, %bv16
    %sum1 = add.i16 %sum0, %acar
    %sum8 = trunc.i8 %sum1
    store.i8 %sum8, %ap, align 1
    %acar1 = shr.i16 %sum1, 8
    %adi1 = add.i16 %adi, 1
    jmp add_loop(%adi1, %acar1)
cmp_loop (%ci: i16):
    %cdone = cmp_lt_s.i16 %ci, 0
    br %cdone, ret_pos_zero, cmp_step
cmp_step:
    %cp_p = ptr_add.i16 %p, %ci
    %cc_p = ptr_add.i16 %cv, %ci
    %cpv = load.i8 %cp_p, align 1
    %ccv = load.i8 %cc_p, align 1
    %cne = cmp_ne.i8 %cpv, %ccv
    br %cne, cmp_found, cmp_next
cmp_next:
    %ci1 = sub.i16 %ci, 1
    jmp cmp_loop(%ci1)
cmp_found:
    %cgt = cmp_gt_u.i8 %cpv, %ccv
    br %cgt, sub_p_c, sub_c_p
ret_pos_zero:
    %pz = const.f64 0.0
    ret %pz
sub_p_c:
    jmp do_sub(%p, %cv, %sp)
sub_c_p:
    jmp do_sub(%cv, %p, %sc)
do_sub (%hi: ptr, %lo: ptr, %sr_s: i8):
    jmp sub_loop(0, 0)
sub_loop (%si: i16, %sbor: i16):
    %sdone = cmp_ge_s.i16 %si, 24
    br %sdone, have_r(%er0, %sr_s), sub_step
sub_step:
    %shp = ptr_add.i16 %hi, %si
    %slp = ptr_add.i16 %lo, %si
    %sdp = ptr_add.i16 %p, %si
    %shv = load.i8 %shp, align 1
    %slv = load.i8 %slp, align 1
    %sh16 = zext.i16 %shv
    %sl16 = zext.i16 %slv
    %d0 = sub.i16 %sh16, %sl16
    %d1 = sub.i16 %d0, %sbor
    %d8 = trunc.i8 %d1
    store.i8 %d8, %sdp, align 1
    %nb_b = cmp_lt_s.i16 %d1, 0
    %sbor1 = zext.i16 %nb_b
    %si1 = add.i16 %si, 1
    jmp sub_loop(%si1, %sbor1)
have_r (%er_w: i16, %sr: i8):
    %b23_w = load.i8 %p23, align 1
    %b23_z = cmp_eq.i8 %b23_w, 0
    br %b23_z, shift_byte, chk_ovf(%er_w)
shift_byte:
    call @_shl192_n(%p, 8)
    %er_w1 = sub.i16 %er_w, 8
    jmp have_r(%er_w1, %sr)
chk_ovf (%er_o: i16):
    %b23_o = load.i8 %p23, align 1
    %ov_m = and.i8 %b23_o, 192
    %has_ov = cmp_ne.i8 %ov_m, 0
    br %has_ov, shr1_ovf, norm_l(%er_o)
shr1_ovf:
    call @_shr192_sticky(%p, 1)
    %ner_o = add.i16 %er_o, 1
    jmp chk_ovf(%ner_o)
norm_l (%er_l: i16):
    %b23_l = load.i8 %p23, align 1
    %t61 = and.i8 %b23_l, 32
    %n_done = cmp_ne.i8 %t61, 0
    br %n_done, chk_sub(%er_l), shl1_step
shl1_step:
    call @_shl192_n(%p, 1)
    %ner_l = sub.i16 %er_l, 1
    jmp norm_l(%ner_l)
chk_sub (%er_f: i16):
    %ebias0 = add.i16 %er_f, 1023
    %is_sub = cmp_le_s.i16 %ebias0, 0
    br %is_sub, do_sub_sh, do_round(%ebias0)
do_sub_sh:
    %sh_sub = sub.i16 1, %ebias0
    call @_shr192_sticky(%p, %sh_sub)
    jmp do_round(0)
do_round (%ebias: i16):
    jmp st_loop(0, 0)
st_loop (%sti: i16, %st_acc: i8):
    %st_done = cmp_ge_s.i16 %sti, 17
    br %st_done, round_calc, st_step
st_step:
    %stp = ptr_add.i16 %p, %sti
    %stb = load.i8 %stp, align 1
    %st_acc1 = or.i8 %st_acc, %stb
    %sti1 = add.i16 %sti, 1
    jmp st_loop(%sti1, %st_acc1)
round_calc:
    %rr2_raw = load.i64 %p2, align 2
    %rr2 = bswap.i64 %rr2_raw
    %sig0 = shr.i64 %rr2, 9
    %p17 = ptr_add.i16 %p, 17
    %b17 = load.i8 %p17, align 1
    %g_bit = and.i8 %b17, 1
    %g_nz = cmp_ne.i8 %g_bit, 0
    %st_nz = cmp_ne.i8 %st_acc, 0
    %sig_lsb64 = and.i64 %sig0, 1
    %sig_odd = cmp_ne.i64 %sig_lsb64, 0
    %st_or_odd = or.i8 %st_nz, %sig_odd
    %rup = and.i8 %g_nz, %st_or_odd
    br %rup, inc_sig, pack(%ebias, %sig0)
inc_sig:
    %sig1 = add.i64 %sig0, 1
    %ebi_z = cmp_eq.i16 %ebias, 0
    br %ebi_z, inc_sub, inc_norm
inc_sub:
    %imp_s = const.i64 0x10000000000000
    %c_sub = cmp_eq.i64 %sig1, %imp_s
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
    %sr64 = zext.i64 %sr
    %sr_sh = shl.i64 %sr64, 63
    %ovf_e = cmp_ge_s.i16 %ef, 2047
    br %ovf_e, ret_ovf_inf, ret_norm
ret_ovf_inf:
    %inf_b2 = const.i64 0x7FF0000000000000
    %ri = or.i64 %sr_sh, %inf_b2
    %rif = bitcast.f64 %ri
    ret %rif
ret_norm:
    %ef64 = zext.i64 %ef
    %ef_s = shl.i64 %ef64, 52
    %mf = and.i64 %sigf, %mmask
    %r_se = or.i64 %sr_sh, %ef_s
    %r_all = or.i64 %r_se, %mf
    %res_f = bitcast.f64 %r_all
    ret %res_f
.endproc

.proc export @truncf (%x: f32) : f32, cc "c", nounwind
entry:
    %u = bitcast.i32 %x
    %es = shr.i32 %u, 23
    %em = and.i32 %es, 255
    %e16 = trunc.i16 %em
    %exp = sub.i16 %e16, 127
    %lt0 = cmp_lt_s.i16 %exp, 0
    br %lt0, ret_z, chk_hi
ret_z:
    %sm = const.i32 -2147483648
    %z = and.i32 %u, %sm
    %zf = bitcast.f32 %z
    ret %zf
chk_hi:
    %ge23 = cmp_ge_s.i16 %exp, 23
    br %ge23, ret_x, mask_it
ret_x:
    ret %x
mask_it:
    %sh = sub.i16 23, %exp
    %sh32 = zext.i32 %sh
    %one = const.i32 1
    %unit = shl.i32 %one, %sh32
    %m = sub.i32 %unit, 1
    %nm = xor.i32 %m, -1
    %r = and.i32 %u, %nm
    %rf = bitcast.f32 %r
    ret %rf
.endproc

.proc export @floorf (%x: f32) : f32, cc "c", nounwind
entry:
    %u = bitcast.i32 %x
    %es = shr.i32 %u, 23
    %em = and.i32 %es, 255
    %e16 = trunc.i16 %em
    %exp = sub.i16 %e16, 127
    %s32 = shr.i32 %u, 31
    %neg = cmp_ne.i32 %s32, 0
    %ge23 = cmp_ge_s.i16 %exp, 23
    br %ge23, ret_x, chk_lt0
ret_x:
    ret %x
chk_lt0:
    %lt0 = cmp_lt_s.i16 %exp, 0
    br %lt0, small, normal
small:
    %au = and.i32 %u, 2147483647
    %iz = cmp_eq.i32 %au, 0
    br %iz, ret_x, sm_nz
sm_nz:
    %m1 = const.i32 -1082130432
    %ru = select.i32 %neg, %m1, 0
    %rf = bitcast.f32 %ru
    ret %rf
normal:
    %sh = sub.i16 23, %exp
    %sh32 = zext.i32 %sh
    %one = const.i32 1
    %unit = shl.i32 %one, %sh32
    %m = sub.i32 %unit, 1
    %fr = and.i32 %u, %m
    %fz = cmp_eq.i32 %fr, 0
    br %fz, ret_x, do_fl
do_fl:
    %nm = xor.i32 %m, -1
    %t = and.i32 %u, %nm
    %tu = add.i32 %t, %unit
    %ru2 = select.i32 %neg, %tu, %t
    %rf2 = bitcast.f32 %ru2
    ret %rf2
.endproc

.proc export @ceilf (%x: f32) : f32, cc "c", nounwind
entry:
    %u = bitcast.i32 %x
    %es = shr.i32 %u, 23
    %em = and.i32 %es, 255
    %e16 = trunc.i16 %em
    %exp = sub.i16 %e16, 127
    %s32 = shr.i32 %u, 31
    %neg = cmp_ne.i32 %s32, 0
    %ge23 = cmp_ge_s.i16 %exp, 23
    br %ge23, ret_x, chk_lt0
ret_x:
    ret %x
chk_lt0:
    %lt0 = cmp_lt_s.i16 %exp, 0
    br %lt0, small, normal
small:
    %au = and.i32 %u, 2147483647
    %iz = cmp_eq.i32 %au, 0
    br %iz, ret_x, sm_nz
sm_nz:
    %mz = const.i32 -2147483648
    %p1 = const.i32 1065353216
    %ru = select.i32 %neg, %mz, %p1
    %rf = bitcast.f32 %ru
    ret %rf
normal:
    %sh = sub.i16 23, %exp
    %sh32 = zext.i32 %sh
    %one = const.i32 1
    %unit = shl.i32 %one, %sh32
    %m = sub.i32 %unit, 1
    %fr = and.i32 %u, %m
    %fz = cmp_eq.i32 %fr, 0
    br %fz, ret_x, do_cl
do_cl:
    %nm = xor.i32 %m, -1
    %t = and.i32 %u, %nm
    %tu = add.i32 %t, %unit
    %ru2 = select.i32 %neg, %t, %tu
    %rf2 = bitcast.f32 %ru2
    ret %rf2
.endproc

.proc export @roundf (%x: f32) : f32, cc "c", nounwind
entry:
    %u = bitcast.i32 %x
    %es = shr.i32 %u, 23
    %em = and.i32 %es, 255
    %e16 = trunc.i16 %em
    %exp = sub.i16 %e16, 127
    %sm = const.i32 -2147483648
    %sbit = and.i32 %u, %sm
    %ge23 = cmp_ge_s.i16 %exp, 23
    br %ge23, ret_x, chk_m1
ret_x:
    ret %x
chk_m1:
    %ltm1 = cmp_lt_s.i16 %exp, -1
    br %ltm1, ret_sz, chk_eqm1
ret_sz:
    %sf = bitcast.f32 %sbit
    ret %sf
chk_eqm1:
    %eqm1 = cmp_eq.i16 %exp, -1
    br %eqm1, ret_s1, normal
ret_s1:
    %p1 = const.i32 1065353216
    %s1 = or.i32 %sbit, %p1
    %s1f = bitcast.f32 %s1
    ret %s1f
normal:
    %sh = sub.i16 23, %exp
    %sh32 = zext.i32 %sh
    %one = const.i32 1
    %unit = shl.i32 %one, %sh32
    %half = shr.i32 %unit, 1
    %m = sub.i32 %unit, 1
    %nm = xor.i32 %m, -1
    %t = and.i32 %u, %nm
    %fr = and.i32 %u, %m
    %up = cmp_ge_u.i32 %fr, %half
    %tu = add.i32 %t, %unit
    %ru = select.i32 %up, %tu, %t
    %rf = bitcast.f32 %ru
    ret %rf
.endproc

.proc export @sqrtf (%x: f32) : f32, cc "c", nounwind
entry:
    %xd = fpext.f64 %x
    %rd = call @sqrt(%xd)
    %r = fptrunc.f32 %rd
    ret %r
.endproc

.proc export @fmaf (%a: f32, %b: f32, %c: f32) : f32, cc "c", nounwind
entry:
    %ea_p = alloca i16, align 2
    %eb_p = alloca i16, align 2
    %ec_p = alloca i16, align 2
    %ma_p = alloca i32, align 2
    %mb_p = alloca i32, align 2
    %mc_p = alloca i32, align 2
    %pm_p = alloca i64, align 2
    %cm_p = alloca i64, align 2
    %au = bitcast.i32 %a
    %bu = bitcast.i32 %b
    %cu = bitcast.i32 %c
    %sa32 = shr.i32 %au, 31
    %sa = trunc.i8 %sa32
    %sb32 = shr.i32 %bu, 31
    %sb = trunc.i8 %sb32
    %sc32 = shr.i32 %cu, 31
    %sc = trunc.i8 %sc32
    %sp = xor.i8 %sa, %sb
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
    store.i16 %ea0, %ea_p, align 2
    store.i16 %eb0, %eb_p, align 2
    store.i16 %ec0, %ec_p, align 2
    store.i32 %ma0, %ma_p, align 2
    store.i32 %mb0, %mb_p, align 2
    store.i32 %mc0, %mc_p, align 2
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
    %qnan_b = const.i32 0x7FC00000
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
    %sdiff = cmp_ne.i8 %sp, %sc
    %inf_cancel = and.i8 %ec_inf, %sdiff
    br %inf_cancel, ret_qnan, ret_sp_inf
ret_sp_inf:
    %sp32 = zext.i32 %sp
    %sp_s = shl.i32 %sp32, 31
    %inf_b1 = const.i32 0x7F800000
    %spi = or.i32 %sp_s, %inf_b1
    %spif = bitcast.f32 %spi
    ret %spif
chk_c_inf:
    br %ec_inf, ret_c, chk_ab_zero
ret_c:
    ret %c
chk_ab_zero:
    %ab_zero = or.i8 %a_zero, %b_zero
    br %ab_zero, handle_ab_zero, do_norm_ab
handle_ab_zero:
    br %c_zero, ret_zero_sign, ret_c
ret_zero_sign:
    %sz = and.i8 %sp, %sc
    %sz32 = zext.i32 %sz
    %szs = shl.i32 %sz32, 31
    %szf = bitcast.f32 %szs
    ret %szf
do_norm_ab:
    call @_norm23(%ea_p, %ma_p)
    call @_norm23(%eb_p, %mb_p)
    %ea = load.i16 %ea_p, align 2
    %eb = load.i16 %eb_p, align 2
    %ma = load.i32 %ma_p, align 2
    %mb = load.i32 %mb_p, align 2
    %ma64 = zext.i64 %ma
    %mb64 = zext.i64 %mb
    %pm0 = call @_mul64(%ma64, %mb64)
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
    store.i64 %pm, %pm_p, align 2
    br %c_zero, have_r(%ep, %sp), align_c
align_c:
    call @_norm23(%ec_p, %mc_p)
    %ec = load.i16 %ec_p, align 2
    %mc = load.i32 %mc_p, align 2
    %ec_unb = sub.i16 %ec, 127
    %mc64 = zext.i64 %mc
    %cm = shl.i64 %mc64, 38
    store.i64 %cm, %cm_p, align 2
    %ep_ge = cmp_ge_s.i16 %ep, %ec_unb
    br %ep_ge, shift_c, shift_p
shift_c:
    %diff_c = sub.i16 %ep, %ec_unb
    call @_shr64_sticky(%cm_p, %diff_c)
    jmp aligned(%ep)
shift_p:
    %diff_p = sub.i16 %ec_unb, %ep
    call @_shr64_sticky(%pm_p, %diff_p)
    jmp aligned(%ec_unb)
aligned (%er0: i16):
    %pal = load.i64 %pm_p, align 2
    %cal = load.i64 %cm_p, align 2
    %same_s = cmp_eq.i8 %sp, %sc
    br %same_s, do_add, cmp_eq_pc
do_add:
    %r_add = add.i64 %pal, %cal
    store.i64 %r_add, %pm_p, align 2
    jmp have_r(%er0, %sp)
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
    store.i64 %r_sub, %pm_p, align 2
    %sr_sub = select.i8 %gt_pc, %sp, %sc
    jmp have_r(%er0, %sr_sub)
have_r (%er1: i16, %sr: i8):
    %r1 = load.i64 %pm_p, align 2
    %b62 = const.i64 0x4000000000000000
    %t62 = and.i64 %r1, %b62
    %has62 = cmp_ne.i64 %t62, 0
    br %has62, renorm_ovf, norm_l(%er1)
renorm_ovf:
    call @_shr64_sticky(%pm_p, 1)
    %er_ov = add.i16 %er1, 1
    jmp chk_sub(%er_ov)
norm_l (%er_l: i16):
    %r_l = load.i64 %pm_p, align 2
    %b61 = const.i64 0x2000000000000000
    %t61 = and.i64 %r_l, %b61
    %n_done = cmp_ne.i64 %t61, 0
    br %n_done, chk_sub(%er_l), norm_step
norm_step:
    %r_ln = shl.i64 %r_l, 1
    store.i64 %r_ln, %pm_p, align 2
    %er_ln = sub.i16 %er_l, 1
    jmp norm_l(%er_ln)
chk_sub (%er_f: i16):
    %ebias0 = add.i16 %er_f, 127
    %is_sub = cmp_le_s.i16 %ebias0, 0
    br %is_sub, sub_sh_chk, do_round(%ebias0)
sub_sh_chk:
    %sh_sub = sub.i16 1, %ebias0
    call @_shr64_sticky(%pm_p, %sh_sub)
    jmp do_round(0)
do_round (%ebias: i16):
    %rr = load.i64 %pm_p, align 2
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
    %imp_s = const.i32 0x800000
    %c_sub = cmp_eq.i32 %sig1, %imp_s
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
    %sr32 = zext.i32 %sr
    %sr_s = shl.i32 %sr32, 31
    %ovf_e = cmp_ge_s.i16 %ef, 255
    br %ovf_e, ret_ovf_inf, ret_norm
ret_ovf_inf:
    %inf_b2 = const.i32 0x7F800000
    %ri = or.i32 %sr_s, %inf_b2
    %rif = bitcast.f32 %ri
    ret %rif
ret_norm:
    %ef32 = zext.i32 %ef
    %ef_s = shl.i32 %ef32, 23
    %mf = and.i32 %sigf, %mmask
    %r_se = or.i32 %sr_s, %ef_s
    %r_all = or.i32 %r_se, %mf
    %res_f = bitcast.f32 %r_all
    ret %res_f
.endproc
