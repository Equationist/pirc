// EXPECT_RET: 0
// Regression test for Audit D4 (isel_common.c: pir_mir_opt_lsr32):
// Loop-invariant header block parameters (%base, %stride, %limit) passed unchanged
// on the backedge are defined ONLY in preheader's terminal MI_PCOPY (self-copies
// in latch are elided). LSR32 must NOT treat them as available before preheader's
// MI_PCOPY or as parallel-copy sources in preheader's same MI_PCOPY.
target "aarch64-apple-darwin"

@arr = global [16 x i32] = {
    10, 20, 30, 40, 50, 60, 70, 80,
    90, 100, 110, 120, 130, 140, 150, 160
}, align 4

// Test 1: header block params carry loop-invariant %base and %limit (sh = 2, guarded > 0)
func @sum_header_param_base(%ptr: ptr, %n: i32) -> i32 noinline nounwind {
.entry:
    %gt0 = cmp_gt_s.i32 %n, 0
    br %gt0, .pre, .empty
.empty:
    ret 0
.pre:
    jmp .loop(%ptr, %n, 0, 0)
.loop(%base: ptr, %lim: i32, %i: i32, %acc: i32):
    %off = shl.i32 %i, 2
    %p = ptr_add.i32 %base, %off
    %v = load.i32 %p, align 4
    %acc2 = add.i32 %acc, %v [wrap]
    %i2 = add.i32 %i, 1 [wrap]
    %cont = cmp_lt_s.i32 %i2, %lim
    br %cont, .loop(%base, %lim, %i2, %acc2), .done
.done:
    ret %acc2
}

// Test 2: header block params carry loop-invariant %base and %stride (strided multiply)
func @sum_header_param_stride(%ptr: ptr, %step: i32, %n: i32) -> i32 noinline nounwind {
.entry:
    %gt0 = cmp_gt_s.i32 %n, 0
    br %gt0, .pre, .empty
.empty:
    ret 0
.pre:
    jmp .loop(%ptr, %step, %n, 0, 0)
.loop(%base: ptr, %stride: i32, %lim: i32, %i: i32, %acc: i32):
    %idx = mul.i32 %i, %stride [wrap]
    %off = shl.i32 %idx, 2
    %p = ptr_add.i32 %base, %off
    %v = load.i32 %p, align 4
    %acc2 = add.i32 %acc, %v [wrap]
    %i2 = add.i32 %i, 1 [wrap]
    %cont = cmp_lt_s.i32 %i2, %lim
    br %cont, .loop(%base, %stride, %lim, %i2, %acc2), .done
.done:
    ret %acc2
}

export func @main() -> i32 cc "c" nounwind {
.entry:
    %a = addr @arr
    // Sum of 10..80 (8 elements) = 360
    %s1 = call @sum_header_param_base(%a, 8)
    %ok1 = cmp_eq.i32 %s1, 360
    br %ok1, .t2, .fail1
.fail1:
    ret 1
.t2:
    // Sum of elements 0, 2, 4, 6, 8, 10 (10+30+50+70+90+110) = 360
    %s2 = call @sum_header_param_stride(%a, 2, 6)
    %ok2 = cmp_eq.i32 %s2, 360
    br %ok2, .t3, .fail2
.fail2:
    ret 2
.t3:
    // Sum of elements 0, 3, 6, 9, 12 (10+40+70+100+130) = 350
    %s3 = call @sum_header_param_stride(%a, 3, 5)
    %ok3 = cmp_eq.i32 %s3, 350
    br %ok3, .pass, .fail3
.fail3:
    ret 3
.pass:
    ret 0
}
