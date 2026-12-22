; OPT_LEVEL: -O3
; EXPECT_LIR_CONTAINS: select.v4i32
; EXPECT_LIR_CONTAINS: store.v8i8
; EXPECT_RET: 0
; Tests Phase 7C:
;   1. Predicated/clamped i8 store loop with cross-width select.i8(cmp.i32, ...) -> select.v4i32 + store.v8i8
;   2. Bounded early-exit inner loop unrolling (median5 insertion-sort pattern)

.target "aarch64-apple-darwin"

.proc @requant_clamp_i8 (%out: ptr noalias, %acc: ptr noalias, %mult: ptr noalias, %n: i32) : void, cc "c", noinline
entry:
    jmp hdr(0)
hdr (%i: i32):
    %c = cmp_lt_s.i32 %i, %n
    br %c, body, done
body:
    %i64 = sext.i64 %i
    %off = shl.i64 %i64, 2
    %pa  = ptr_add.i64 %acc, %off [inbounds]
    %pm  = ptr_add.i64 %mult, %off [inbounds]
    %va  = load.i32 %pa, align 4
    %vm  = load.i32 %pm, align 4
    %pr  = mul.i32 %va, %vm [unsafe_s]
    %rd  = add.i32 %pr, 128 [unsafe_s]
    %sc  = sar.i32 %rd, 8
    %lt0 = cmp_lt_s.i32 %sc, 0
    %g64 = cmp_gt_s.i32 %sc, 64
    %tr  = trunc.i8 %sc
    %s1  = select.i8 %g64, 64, %tr
    %s2  = select.i8 %lt0, 0, %s1
    %po  = ptr_add.i64 %out, %i64 [inbounds]
    store.i8 %s2, %po, align 1
    %ni  = add.i32 %i, 1 [unsafe_s]
    jmp hdr(%ni)
done:
    ret
.endproc

.proc @median5_early_exit (%w0: i16, %w1: i16, %w2: i16, %w3: i16, %w4: i16) : i16, cc "c", noinline
entry:
    %a = alloca.ptr 10, align 2
    store.i16 %w0, %a, align 2
    %p1 = ptr_add.i64 %a, 2
    store.i16 %w1, %p1, align 2
    %p2 = ptr_add.i64 %a, 4
    store.i16 %w2, %p2, align 2
    %p3 = ptr_add.i64 %a, 6
    store.i16 %w3, %p3, align 2
    %p4 = ptr_add.i64 %a, 8
    store.i16 %w4, %p4, align 2
    jmp outer(1)
outer (%i: i32):
    %oc = cmp_lt_s.i32 %i, 5
    br %oc, obody, odone
obody:
    %i64 = sext.i64 %i
    %iof = shl.i64 %i64, 1
    %pi  = ptr_add.i64 %a, %iof
    %v   = load.i16 %pi, align 2
    %j0  = sub.i32 %i, 1
    jmp inner(%j0)
inner (%j: i32):
    %c0 = cmp_ge_s.i32 %j, 0
    br %c0, ichk, idn
ichk:
    %j64 = sext.i64 %j
    %jof = shl.i64 %j64, 1
    %pj  = ptr_add.i64 %a, %jof
    %aj  = load.i16 %pj, align 2
    %c1  = cmp_gt_s.i16 %aj, %v
    br %c1, ishift, idn
ishift:
    %jp1 = add.i32 %j, 1
    %jp64 = sext.i64 %jp1
    %jpof = shl.i64 %jp64, 1
    %pjp  = ptr_add.i64 %a, %jpof
    store.i16 %aj, %pjp, align 2
    %nj = sub.i32 %j, 1
    jmp inner(%nj)
idn:
    %fj = add.i32 %j, 1
    %fj64 = sext.i64 %fj
    %fjof = shl.i64 %fj64, 1
    %pfj  = ptr_add.i64 %a, %fjof
    store.i16 %v, %pfj, align 2
    %ni = add.i32 %i, 1
    jmp outer(%ni)
odone:
    %res = load.i16 %p2, align 2
    ret %res
.endproc

.proc export @main () : i32, cc "c"
entry:
    %acc  = alloca.ptr 64, align 4
    %mult = alloca.ptr 64, align 4
    %out  = alloca.ptr 16, align 8
    jmp init(0)
init (%i: i32):
    %c = cmp_lt_s.i32 %i, 16
    br %c, ib, idone
ib:
    %i64 = sext.i64 %i
    %off = shl.i64 %i64, 2
    %pa  = ptr_add.i64 %acc, %off
    %pm  = ptr_add.i64 %mult, %off
    %av  = sub.i32 %i, 4
    %av2 = mul.i32 %av, 200
    store.i32 %av2, %pa, align 4
    store.i32 10, %pm, align 4
    %ni = add.i32 %i, 1
    jmp init(%ni)
idone:
    call @requant_clamp_i8(%out, %acc, %mult, 16)
    ; i=0: (-800*10+128)>>8 = -31 -> clamp 0
    ; i=8: (800*10+128)>>8  = 31  -> 31
    ; i=15: (2200*10+128)>>8 = 86 -> clamp 64
    %o0  = load.i8 %out, align 1
    %p8  = ptr_add.i64 %out, 8
    %o8  = load.i8 %p8, align 1
    %p15 = ptr_add.i64 %out, 15
    %o15 = load.i8 %p15, align 1
    %med = call @median5_early_exit(90, 10, 50, 30, 70)

    %ok0 = cmp_eq.i8 %o0, 0
    %ok1 = cmp_eq.i8 %o8, 31
    %ok2 = cmp_eq.i8 %o15, 64
    %ok3 = cmp_eq.i16 %med, 50
    %m01 = and.i8 %ok0, %ok1
    %m23 = and.i8 %ok2, %ok3
    %all = and.i8 %m01, %m23
    %ret = select.i32 %all, 0, 1
    ret %ret
.endproc
