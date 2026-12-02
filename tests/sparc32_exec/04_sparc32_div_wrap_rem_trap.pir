// Regression test for BE32-04: div_s [wrap] followed by trapping rem_s must trap on INT_MIN / -1.

func @do_div_wrap_rem_trap(%a: i32, %b: i32) -> i32 cc "c" noinline nounwind {
.entry:
    %q = div_s.i32 %a, %b [wrap]
    %r = rem_s.i32 %a, %b
    %s = add.i32 %q, %r
    ret %s
}

export func @main() -> i32 cc "c" nounwind {
.entry:
    %r = call @do_div_wrap_rem_trap(-2147483648, -1)
    ret 0
}
