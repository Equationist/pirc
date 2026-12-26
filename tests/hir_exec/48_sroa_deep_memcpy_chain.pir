; MODE: HIR
; Regression test: SROA sroa_expand_small_mem_copies backward monotone fixpoint
; over deep (>4-hop) alloca-to-alloca memcpy chains (both external copy-out and
; final scalar field read). A truncated 4-pass loop drops upstream copies as dead.
; EXPECT_RET: 0

.type @Rec40, struct
    .field i64
    .field i64
    .field i64
    .field i64
    .field i64
.endtype

.proc @deep_chain_out (%out: ptr, %seed: i32) : void, cc "c", nounwind, noinline
entry:
    %a0 = alloca @Rec40
    %a1 = alloca @Rec40
    %a2 = alloca @Rec40
    %a3 = alloca @Rec40
    %a4 = alloca @Rec40
    %a5 = alloca @Rec40
    %a6 = alloca @Rec40
    %a7 = alloca @Rec40
    %s64 = sext.i64 %seed
    %p0 = field_ptr @Rec40, %a0, 0
    %p1 = field_ptr @Rec40, %a0, 1
    %p2 = field_ptr @Rec40, %a0, 2
    %p3 = field_ptr @Rec40, %a0, 3
    %p4 = field_ptr @Rec40, %a0, 4
    %v1 = add.i64 %s64, 10
    %v2 = add.i64 %s64, 20
    %v3 = add.i64 %s64, 30
    %v4 = add.i64 %s64, 40
    store.i64 %s64, %p0, align 8
    store.i64 %v1, %p1, align 8
    store.i64 %v2, %p2, align 8
    store.i64 %v3, %p3, align 8
    store.i64 %v4, %p4, align 8
    %c0 = cmp_ne.i32 %seed, 0
    br %c0, hop1, hop1_alt
hop1:
    memcpy %a1, %a0, 40, align 8
    jmp hop2
hop1_alt:
    memcpy %a1, %a0, 40, align 8
    jmp hop2
hop2:
    memcpy %a2, %a1, 40, align 8
    jmp hop3
hop3:
    memcpy %a3, %a2, 40, align 8
    jmp hop4
hop4:
    memcpy %a4, %a3, 40, align 8
    jmp hop5
hop5:
    memcpy %a5, %a4, 40, align 8
    jmp hop6
hop6:
    memcpy %a6, %a5, 40, align 8
    jmp hop7
hop7:
    memcpy %a7, %a6, 40, align 8
    memcpy %out, %a7, 40, align 8
    ret
.endproc

.proc @deep_chain_scalar (%seed: i32) : i64, cc "c", nounwind, noinline
entry:
    %b0 = alloca @Rec40
    %b1 = alloca @Rec40
    %b2 = alloca @Rec40
    %b3 = alloca @Rec40
    %b4 = alloca @Rec40
    %b5 = alloca @Rec40
    %b6 = alloca @Rec40
    %b7 = alloca @Rec40
    %s64 = sext.i64 %seed
    %q0 = field_ptr @Rec40, %b0, 0
    %q1 = field_ptr @Rec40, %b0, 1
    %q2 = field_ptr @Rec40, %b0, 2
    %q3 = field_ptr @Rec40, %b0, 3
    %q4 = field_ptr @Rec40, %b0, 4
    %w4 = add.i64 %s64, 100
    store.i64 1, %q0, align 8
    store.i64 2, %q1, align 8
    store.i64 3, %q2, align 8
    store.i64 4, %q3, align 8
    store.i64 %w4, %q4, align 8
    memcpy %b1, %b0, 40, align 8
    jmp s2
s2:
    memcpy %b2, %b1, 40, align 8
    jmp s3
s3:
    memcpy %b3, %b2, 40, align 8
    jmp s4
s4:
    memcpy %b4, %b3, 40, align 8
    jmp s5
s5:
    memcpy %b5, %b4, 40, align 8
    jmp s6
s6:
    memcpy %b6, %b5, 40, align 8
    jmp s7
s7:
    memcpy %b7, %b6, 40, align 8
    %r4p = field_ptr @Rec40, %b7, 4
    %r4 = load.i64 %r4p, align 8
    ret %r4
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %res = alloca @Rec40
    call @deep_chain_out(%res, 7)
    %f0p = field_ptr @Rec40, %res, 0
    %f1p = field_ptr @Rec40, %res, 1
    %f2p = field_ptr @Rec40, %res, 2
    %f3p = field_ptr @Rec40, %res, 3
    %f4p = field_ptr @Rec40, %res, 4
    %f0 = load.i64 %f0p, align 8
    %f1 = load.i64 %f1p, align 8
    %f2 = load.i64 %f2p, align 8
    %f3 = load.i64 %f3p, align 8
    %f4 = load.i64 %f4p, align 8
    %t1 = add.i64 %f0, %f1
    %t2 = add.i64 %t1, %f2
    %t3 = add.i64 %t2, %f3
    %sum = add.i64 %t3, %f4
    ; 7 + 17 + 27 + 37 + 47 = 135
    %ok1 = cmp_eq.i64 %sum, 135
    br %ok1, chk2, fail1
chk2:
    %sc = call @deep_chain_scalar(23)
    %ok2 = cmp_eq.i64 %sc, 123
    br %ok2, pass, fail2
pass:
    ret 0
fail1:
    ret 1
fail2:
    ret 2
.endproc
