; MODE: LIR
; OPT_LEVEL: -O2
; EXPECT_RET: 0
; EXPECT_NO_CRITICAL_EDGES: true
; Regression (B2): pir_opt_edge_split must split parallel critical edges from the
; same predecessor block (cfg.preds deduplicates predecessor blocks, so edge
; multiplicity must be tallied across every terminator target slot).

.target "aarch64-apple-darwin"

.proc @parallel_br_crit (%c: i8, %x: i32) : i32, nounwind, noinline
entry:
    %a1 = add.i32 %x, 1
    %a2 = add.i32 %x, 2
    %a3 = add.i32 %x, 3
    %a4 = add.i32 %x, 4
    %b1 = add.i32 %x, 10
    %b2 = add.i32 %x, 20
    %b3 = add.i32 %x, 30
    %b4 = add.i32 %x, 40
    br %c, merge(%x, %a1, %a2, %a3, %a4), merge(%x, %b1, %b2, %b3, %b4)
merge (%p0: i32, %p1: i32, %p2: i32, %p3: i32, %p4: i32):
    %s1 = add.i32 %p0, %p1
    %s2 = add.i32 %s1, %p2
    %s3 = add.i32 %s2, %p3
    %s4 = add.i32 %s3, %p4
    ret %s4
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %r1 = call @parallel_br_crit(1, 1)
    %r2 = call @parallel_br_crit(0, 1)
    %ok1 = cmp_eq.i32 %r1, 15
    %ok2 = cmp_eq.i32 %r2, 105
    %ok = and.i8 %ok1, %ok2
    %ret = select.i32 %ok, 0, 1
    ret %ret
.endproc
