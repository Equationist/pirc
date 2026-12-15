; OPT_LEVEL: -O2
; EXPECT_RET: 1
; Regression (B1-1): gvn_known_zero_bits_rec must not leak path-sensitive
; ctx->ranges from the current block across a loop header backedge.
.target "aarch64-apple-darwin"

.proc @loop_backedge_range (%init_q: i32) : i32, nounwind, noinline
entry:
    jmp hdr(0, %init_q)
hdr (%p: i32, %q: i32):
    %is0 = cmp_eq.i32 %q, 0
    br %is0, check, latch
check:
    %r = and.i32 %p, 1
    ret %r
latch:
    jmp hdr(%q, 0)
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %r = call @loop_backedge_range(3)
    ret %r
.endproc
