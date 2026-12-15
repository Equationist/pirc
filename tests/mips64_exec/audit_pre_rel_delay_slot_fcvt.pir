; MODE: HIR
; EXPECT_RET: 0
; Pre-release regression test for MIPS64 delay-slot barrier completeness:
;   MI_RV32_FCVT_F_WU, MI_RV32_FCVT_WU_F, and MI_RV32_DIVU/REMU must act as
;   delay-slot barriers in mips64_asm.c so instructions before them are never
;   hoisted past them into a trailing branch delay slot.
.target "mips64-unknown-elf"

.proc @fcvt_barrier_branch (%x: i64, %flag: i32) : i64, cc "c", nounwind, noinline
entry:
    %acc = add.i64 %x, 100
    %f = uitofp.f64 %acc
    %u = fptoui.i64 %f
    %c = cmp_ne.i32 %flag, 0
    br %c, taken, fall
taken:
    %r1 = add.i64 %u, 1
    ret %r1
fall:
    %r2 = add.i64 %u, 2
    ret %r2
.endproc

.proc @div_barrier_branch (%a: i64, %b: i64, %flag: i32) : i64, cc "c", nounwind, noinline
entry:
    %a1 = add.i64 %a, 5
    %q = div_u.i64 %a1, %b
    %r = rem_u.i64 %a1, %b
    %s = add.i64 %q, %r
    %c = cmp_eq.i32 %flag, 0
    br %c, zero_b, nz_b
zero_b:
    ret %s
nz_b:
    %s2 = add.i64 %s, 10
    ret %s2
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %v50 = shl.i64 1, 50
    %r2 = call @fcvt_barrier_branch(%v50, 1)
    %exp2 = add.i64 %v50, 101
    %ok1 = cmp_eq.i64 %r2, %exp2
    br %ok1, t2, fail1
fail1:
    ret 1
t2:
    %r3 = call @fcvt_barrier_branch(%v50, 0)
    %exp3 = add.i64 %v50, 102
    %ok2 = cmp_eq.i64 %r3, %exp3
    br %ok2, t3, fail2
fail2:
    ret 2
t3:
    ; Test high-bit u64 (>= 2^63): 0x8000000000000000 + 0 = 2^63 (exact in f64!)
    %hi = shl.i64 1, 63
    %hi_m100 = sub.i64 %hi, 100
    %r4 = call @fcvt_barrier_branch(%hi_m100, 1)
    %exp4 = add.i64 %hi, 1
    %ok3 = cmp_eq.i64 %r4, %exp4
    br %ok3, t4, fail3
fail3:
    ret 3
t4:
    %r5 = call @div_barrier_branch(95, 7, 0)
    ; 100 / 7 = 14, 100 % 7 = 2 => 16
    %ok4 = cmp_eq.i64 %r5, 16
    br %ok4, pass, fail4
fail4:
    ret 4
pass:
    ret 0
.endproc
