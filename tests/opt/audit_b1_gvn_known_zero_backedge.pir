// OPT_LEVEL: -O2
// EXPECT_RET: 1
// Regression (B1-1): gvn_known_zero_bits_rec must not leak path-sensitive
// ctx->ranges from the current block across a loop header backedge.
target "aarch64-apple-darwin"

func @loop_backedge_range(%init_q: i32) -> i32 cc "internal" noinline nounwind {
.entry:
    jmp .hdr(0, %init_q)
.hdr(%p: i32, %q: i32):
    %is0 = cmp_eq.i32 %q, 0
    br %is0, .check, .latch
.check:
    // When called with %init_q=3:
    // Iter 0: %p=0, %q=3 -> .latch -> .hdr(3, 0)
    // Iter 1: %p=3, %q=0 -> .check -> (%p & 1) == 1
    // Path-sensitive range [%q == 0] in .check must NOT apply to %q on the backedge!
    %r = and.i32 %p, 1
    ret %r
.latch:
    jmp .hdr(%q, 0)
}

export func @main() -> i32 cc "c" nounwind {
.entry:
    %r = call @loop_backedge_range(3)
    ret %r
}
