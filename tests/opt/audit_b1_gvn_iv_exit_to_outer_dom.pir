// OPT_LEVEL: -O2
// EXPECT_RET: 42
// EXPECT_LIR_CONTAINS: cmp_lt_s.i8
// Regression (B1-2): gvn_apply_loop_iv_ranges must not treat an exit edge to
// an enclosing dominator (.outer) as the inner loop continuation edge.
target "aarch64-apple-darwin"

func @nested_wrap_exit(%start: i32) -> i32 cc "internal" noinline nounwind {
.entry:
    jmp .outer(%start)
.outer(%cnt: i32):
    %done = cmp_gt_s.i32 %cnt, 0
    br %done, .exit, .b(100)
.b(%p: i8):
    // .outer dominates .b and therefore dominates .body; taking .outer on %c
    // is an EXIT from the inner loop, NOT the loop body!
    %c = cmp_lt_s.i8 %p, 100
    br %c, .outer(1), .body
.body:
    %next = add.i8 %p, 1 [wrap]
    jmp .b(%next)
.exit:
    ret 42
}

export func @main() -> i32 cc "c" nounwind {
.entry:
    %r = call @nested_wrap_exit(0)
    ret %r
}
