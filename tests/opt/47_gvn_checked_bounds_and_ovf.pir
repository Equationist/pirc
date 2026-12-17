; OPT_LEVEL: -O2
; EXPECT_RET: 0
; CHECK-NOT: call @trap_elim
; CHECK: cmp_gt_u.i32
; Regression test: GVN checked bounds/overflow elimination:
;   - add_ovf_s / sub_ovf_s IV range analysis & invariant-step loops (sieve pattern)
;   - 2-result CSE on mul_ovf_s
;   - sext/zext reverse range propagation (and soundness when zext exceeds INT32_MAX)
;   - div_s/rem_s/shr/sar/select & Ada mod PRNG recurrence ranges
;   - dominated pointer non-null tracking (and soundness across non-dominating merges)
;   - OR negated bounds-check folding (x < lo) | (x > hi) -> (x - lo) >_u (hi - lo)
;     with downstream range unwrapping (and soundness for empty ranges lo > hi)
;   - soundness when add_ovf_s overflow flag is ignored and wraps

.target "aarch64-apple-darwin"

.proc extern @trap_elim () : void, cc "c", noreturn
.proc extern @trap_keep () : void, cc "c", noreturn

; 1. Sieve-like loop: P*P <= 200, duplicate P*P CSE, sext bounds check, J := J + P
.proc @sieve_like () : i32, noinline
entry:
    jmp wh_p(2, 0)
wh_p (%p: i32, %acc: i32):
    %sq, %ov0 = mul_ovf_s.i32 %p, %p
    br %ov0, fail0, ok0
fail0:
    call @trap_keep()
    unreachable
ok0:
    %c0 = cmp_le_s.i32 %sq, 200
    br %c0, body_p, done_p
body_p:
    %p64 = sext.i64 %p
    %plo = cmp_lt_s.i64 %p64, 0
    %phi = cmp_gt_s.i64 %p64, 200
    %pbad = or.i8 %plo, %phi
    br %pbad, fail1, ok1
fail1:
    call @trap_elim()
    unreachable
ok1:
    ; Duplicate mul_ovf_s must CSE with %sq, %ov0 above
    %sq2, %ov1 = mul_ovf_s.i32 %p, %p
    br %ov1, fail2, ok2
fail2:
    call @trap_elim()
    unreachable
ok2:
    %c1 = cmp_le_s.i32 %sq2, 200
    br %c1, wh_j(%sq2, %acc), next_p(%acc)
wh_j (%j: i32, %jacc: i32):
    %j64 = sext.i64 %j
    %jlo = cmp_lt_s.i64 %j64, 0
    %jhi = cmp_gt_s.i64 %j64, 200
    %jbad = or.i8 %jlo, %jhi
    br %jbad, fail3, ok3
fail3:
    call @trap_elim()
    unreachable
ok3:
    %nacc = add.i32 %jacc, 1
    %nj, %ovj = add_ovf_s.i32 %j, %p
    br %ovj, fail4, ok4
fail4:
    call @trap_elim()
    unreachable
ok4:
    %cj = cmp_le_s.i32 %nj, 200
    br %cj, wh_j(%nj, %nacc), next_p(%nacc)
next_p (%pacc: i32):
    %np, %ovp = add_ovf_s.i32 %p, 1
    br %ovp, fail5, ok5
fail5:
    call @trap_elim()
    unreachable
ok5:
    jmp wh_p(%np, %pacc)
done_p:
    ret %acc
.endproc

; 2. Spectral-like div_s / sar range propagation into add_ovf_s
.proc @div_sar_chain (%i: i32, %j: i32) : i32, noinline
entry:
    %ilo = cmp_lt_s.i32 %i, 0
    %ihi = cmp_gt_s.i32 %i, 399
    %ibad = or.i8 %ilo, %ihi
    br %ibad, ret0, chk_j
chk_j:
    %jlo = cmp_lt_s.i32 %j, 0
    %jhi = cmp_gt_s.i32 %j, 399
    %jbad = or.i8 %jlo, %jhi
    br %jbad, ret0, in_rng
in_rng:
    %s, %ov0 = add_ovf_s.i32 %i, %j
    br %ov0, fail, ok0
ok0:
    %sp1, %ov1 = add_ovf_s.i32 %s, 1
    br %ov1, fail, ok1
ok1:
    %prod, %ov2 = mul_ovf_s.i32 %s, %sp1
    br %ov2, fail, ok2
ok2:
    %half = div_s.i32 %prod, 2 [wrap]
    %t1, %ov3 = add_ovf_s.i32 %half, %i
    br %ov3, fail, ok3
ok3:
    %t2, %ov4 = add_ovf_s.i32 %t1, 1
    br %ov4, fail, ok4
ok4:
    ret %t2
fail:
    call @trap_elim()
    unreachable
ret0:
    ret 0
.endproc

; 3. Ada mod PRNG recurrence: Seed := (Seed * 1103515245 + 12345) mod 2147483647
.proc @ada_mod_prng (%n: i32) : i32, noinline
entry:
    jmp lp(0, 1234567, 0)
lp (%k: i32, %seed: i64, %sum: i32):
    %c = cmp_lt_s.i32 %k, %n
    br %c, body, done
body:
    %m, %ov0 = mul_ovf_s.i64 %seed, 1103515245
    br %ov0, fail, ok0
ok0:
    %a, %ov1 = add_ovf_s.i64 %m, 12345
    br %ov1, fail, ok1
ok1:
    %cmod = const.i64 2147483647
    %r = rem_s.i64 %a, %cmod [wrap]
    %nz = cmp_ne.i64 %r, 0
    %rn = cmp_lt_s.i64 %r, 0
    %bn = cmp_lt_s.i64 %cmod, 0
    %dif = xor.i8 %rn, %bn
    %adj = and.i8 %nz, %dif
    %sumr = add.i64 %r, %cmod
    %nseed = select.i64 %adj, %sumr, %r
    %r2 = rem_s.i64 %nseed, 100000 [wrap]
    %lo32 = cmp_lt_s.i64 %r2, -2147483648
    %hi32 = cmp_gt_s.i64 %r2, 2147483647
    %bad32 = or.i8 %lo32, %hi32
    br %bad32, fail, ok2
ok2:
    %v32 = trunc.i32 %r2
    %nsum = add.i32 %sum, %v32
    %nk = add.i32 %k, 1
    jmp lp(%nk, %nseed, %nsum)
fail:
    call @trap_elim()
    unreachable
done:
    ret %sum
.endproc

; 4. Dominated pointer non-null check elimination
.proc @ptr_null_dom (%p: ptr) : i32, noinline
entry:
    %nz = cmp_ne.ptr %p, 0
    br %nz, nonnull, isnull
nonnull:
    %dup = cmp_eq.ptr %p, 0
    br %dup, fail, ok
fail:
    call @trap_elim()
    unreachable
ok:
    %v = load.i32 %p, align 4
    ret %v
isnull:
    ret -1
.endproc

; 5. OR negated range check fold (x < 10) | (x > 25) -> cmp_gt_u(x - 10, 15)
;    plus downstream range unwrapping eliminating add_ovf_s(x, 1)
.proc @or_range_fold (%x: i32) : i32, noinline
entry:
    %lo = cmp_lt_s.i32 %x, 10
    %hi = cmp_gt_s.i32 %x, 25
    %bad = or.i8 %lo, %hi
    br %bad, out, in_rng
in_rng:
    %xp1, %ov = add_ovf_s.i32 %x, 1
    br %ov, fail, ok
fail:
    call @trap_elim()
    unreachable
ok:
    ret %xp1
out:
    ret -1
.endproc

; 6. NEGATIVE SOUNDNESS: add_ovf_s whose overflow flag is ignored wraps INT32_MAX -> INT32_MIN
.proc @unchecked_ovf_wrap () : i32, noinline
entry:
    jmp lp(2147483646, 0)
lp (%v: i32, %k: i32):
    %c = cmp_lt_s.i32 %k, 3
    br %c, body, done
body:
    %nv, %ignored_ov = add_ovf_s.i32 %v, 1
    %nk = add.i32 %k, 1
    jmp lp(%nv, %nk)
done:
    %is_neg = cmp_lt_s.i32 %v, 0
    %res = select.i32 %is_neg, 1, 0
    ret %res
.endproc

; 7. NEGATIVE SOUNDNESS: zext.i64(i32) <= 3000000000 must NOT claim i32 >= 0
.proc @zext_high_bit (%x: i32) : i32, noinline
entry:
    %z = zext.i64 %x
    %le = cmp_le_s.i64 %z, 3000000000
    br %le, ok, other
ok:
    %neg = cmp_lt_s.i32 %x, 0
    %r = select.i32 %neg, 1, 0
    ret %r
other:
    ret 0
.endproc

; 8. NEGATIVE SOUNDNESS: empty OR range (x < 10) | (x > 5) is always true
.proc @empty_or_range (%x: i32) : i32, noinline
entry:
    %lo = cmp_lt_s.i32 %x, 10
    %hi = cmp_gt_s.i32 %x, 5
    %bad = or.i8 %lo, %hi
    %r = select.i32 %bad, 1, 0
    ret %r
.endproc

; 9. NEGATIVE SOUNDNESS: non-dominating non-null check must NOT fold null check after merge
.proc @non_dom_null (%flag: i32, %p: ptr) : i32, noinline
entry:
    %c = cmp_ne.i32 %flag, 0
    br %c, check_branch, merge(%p)
check_branch:
    %nz = cmp_ne.ptr %p, 0
    br %nz, merge(%p), ret_zero
merge (%mp: ptr):
    %is_null = cmp_eq.ptr %mp, 0
    br %is_null, ret_zero, load_it
load_it:
    %v = load.i32 %mp, align 4
    ret %v
ret_zero:
    ret 0
.endproc

.proc export @main () : i32, cc "c"
entry:
    %slot = alloca i32, align 4
    store.i32 42, %slot, align 4

    %s1 = call @sieve_like()
    %ok1 = cmp_gt_s.i32 %s1, 0
    br %ok1, t2, fail
t2:
    %s2 = call @div_sar_chain(10, 20)
    ; S=30, (30*31)/2 + 10 + 1 = 465 + 11 = 476
    %ok2 = cmp_eq.i32 %s2, 476
    br %ok2, t3, fail
t3:
    %s3 = call @ada_mod_prng(10)
    %ok3 = cmp_ge_s.i32 %s3, 0
    br %ok3, t4, fail
t4:
    %s4 = call @ptr_null_dom(%slot)
    %ok4 = cmp_eq.i32 %s4, 42
    br %ok4, t5, fail
t5:
    %s5a = call @or_range_fold(15)
    %s5b = call @or_range_fold(9)
    %s5c = call @or_range_fold(26)
    %ok5a = cmp_eq.i32 %s5a, 16
    %ok5b = cmp_eq.i32 %s5b, -1
    %ok5c = cmp_eq.i32 %s5c, -1
    %ok5bc = and.i8 %ok5b, %ok5c
    %ok5 = and.i8 %ok5a, %ok5bc
    br %ok5, t6, fail
t6:
    %s6 = call @unchecked_ovf_wrap()
    %ok6 = cmp_eq.i32 %s6, 1
    br %ok6, t7, fail
t7:
    ; -1294967296 has unsigned value 3000000000 <= 3000000000 and is negative as i32
    %s7 = call @zext_high_bit(-1294967296)
    %ok7 = cmp_eq.i32 %s7, 1
    br %ok7, t8, fail
t8:
    %s8 = call @empty_or_range(7)
    %ok8 = cmp_eq.i32 %s8, 1
    br %ok8, t9, fail
t9:
    %s9a = call @non_dom_null(0, 0)
    %s9b = call @non_dom_null(1, %slot)
    %ok9a = cmp_eq.i32 %s9a, 0
    %ok9b = cmp_eq.i32 %s9b, 42
    %ok9 = and.i8 %ok9a, %ok9b
    br %ok9, pass, fail
pass:
    ret 0
fail:
    ret 1
.endproc
