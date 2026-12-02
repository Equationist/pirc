// Regression test for LoongArch64:
//   B8: fptoui -> i32 must sign-extend to 64 bits to match rv64_frame sext32_known.
//   B3: LSR latch MI_PCOPY live-in IV preservation.
//   B9: div_s [wrap] + trapping rem_s must trap on INT_MIN % -1.

func @fptoui_sext(%x: f64) -> i64 noinline nounwind {
.entry:
    %u = fptoui.i32 %x [unsafe]
    %s = sext.i64 %u
    ret %s
}

func @fptoui_cmp(%x: f64) -> i32 noinline nounwind {
.entry:
    %u = fptoui.i32 %x [unsafe]
    %c = cmp_lt_s.i32 %u, 0
    %r = select.i32 %c, 1, 0
    ret %r
}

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
    %s = call @fptoui_sext(2147483648.0: f64)
    %ok1 = cmp_eq.i64 %s, -2147483648
    br %ok1, .c2, .fail1
.fail1:
    ret 1
.c2:
    %c = call @fptoui_cmp(2147483648.0: f64)
    %ok2 = cmp_eq.i32 %c, 1
    br %ok2, .c3, .fail2
.fail2:
    ret 2
.c3:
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
    %ok3 = cmp_eq.i64 %r, 102
    br %ok3, .c4, .fail3
.fail3:
    ret 3
.c4:
    // Must trap (exit 132) on INT_MIN % -1 even after div_s [wrap].
    %t = call @div_wrap_then_rem_trap(-2147483648: i32, -1: i32)
    ret 0
}
