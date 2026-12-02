// Regression test for B3 (LSR latch MI_PCOPY live-in IV preservation) and
// B9 (RV64 DIV [wrap] + trapping REM CSE must not drop INT_MIN % -1 trap).

func @lsr_latch_prev_iv(%arr: ptr, %n32: i32) -> i64 noinline nounwind {
.entry:
    %n = sext.i64 %n32
    %z = const.i64 0
    %neg1 = const.i64 -1
    %ok0 = cmp_lt_s.i64 %z, %n
    br %ok0, .loop(%z, %neg1, %z), .done(%z, %neg1)
.loop(%i: i64, %prev_i: i64, %sum: i64):
    %off = shl.i64 %i, 3
    %p = ptr_add.i64 %arr, %off
    %v = load.i64 %p, align 8
    %nsum = add.i64 %sum, %v
    %ni = add.i64 %i, 1
    %cond = cmp_lt_s.i64 %ni, %n
    br %cond, .loop(%ni, %i, %nsum), .done(%nsum, %prev_i)
.done(%fsum: i64, %fprev: i64):
    %res = add.i64 %fsum, %fprev
    ret %res
}

func @div_wrap_then_rem_trap(%a: i32, %b: i32) -> i32 noinline nounwind {
.entry:
    %q = div_s.i32 %a, %b [wrap]
    %r = rem_s.i32 %a, %b
    %s = add.i32 %q, %r
    ret %s
}

export func @main() -> i32 {
.entry:
    %buf = alloca [8 x i64], align 8
    %p0 = ptr_add.i64 %buf, 0
    %p1 = ptr_add.i64 %buf, 8
    %p2 = ptr_add.i64 %buf, 16
    %p3 = ptr_add.i64 %buf, 24
    store.i64 10, %p0, align 8
    store.i64 20, %p1, align 8
    store.i64 30, %p2, align 8
    store.i64 40, %p3, align 8
    %r = call @lsr_latch_prev_iv(%buf, 4: i32)
    %ok = cmp_eq.i64 %r, 102
    br %ok, .check_b9, .fail_b3
.fail_b3:
    ret 1
.check_b9:
    // Must trap (exit 132) on INT_MIN % -1 even after div_s [wrap].
    %t = call @div_wrap_then_rem_trap(-2147483648: i32, -1: i32)
    ret 0
}
