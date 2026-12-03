// MODE: LIR
// OPT_LEVEL: -O2
// EXPECT_RET: 0
// EXPECT_NO_CRITICAL_EDGES: true
// Regression (B2): pir_opt_edge_split must split parallel critical edges from the
// same predecessor block (cfg.preds deduplicates predecessor blocks, so edge
// multiplicity must be tallied across every terminator target slot).

target "aarch64-apple-darwin"

func @parallel_br_crit(%c: i8, %x: i32) -> i32 noinline nounwind {
.entry:
    // 5 block parameters prevents if_convert_diamonds (cap 4), leaving two
    // parallel edges .entry -> .merge with distinct arguments.
    %a1 = add.i32 %x, 1 [wrap]
    %a2 = add.i32 %x, 2 [wrap]
    %a3 = add.i32 %x, 3 [wrap]
    %a4 = add.i32 %x, 4 [wrap]
    %b1 = add.i32 %x, 10 [wrap]
    %b2 = add.i32 %x, 20 [wrap]
    %b3 = add.i32 %x, 30 [wrap]
    %b4 = add.i32 %x, 40 [wrap]
    br %c, .merge(%x, %a1, %a2, %a3, %a4), .merge(%x, %b1, %b2, %b3, %b4)

.merge(%p0: i32, %p1: i32, %p2: i32, %p3: i32, %p4: i32):
    %s1 = add.i32 %p0, %p1 [wrap]
    %s2 = add.i32 %s1, %p2 [wrap]
    %s3 = add.i32 %s2, %p3 [wrap]
    %s4 = add.i32 %s3, %p4 [wrap]
    ret %s4
}

export func @main() -> i32 cc "c" nounwind {
.entry:
    %r1 = call @parallel_br_crit(1, 1)
    %r2 = call @parallel_br_crit(0, 1)
    // r1 = 1+2+3+4+5 = 15, r2 = 1+11+21+31+41 = 105
    %ok1 = cmp_eq.i32 %r1, 15
    %ok2 = cmp_eq.i32 %r2, 105
    %ok = and.i8 %ok1, %ok2
    %ret = select.i32 %ok, 0, 1
    ret %ret
}
