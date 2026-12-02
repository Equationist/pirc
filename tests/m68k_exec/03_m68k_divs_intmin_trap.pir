// Regression test for BE32-03: default div_s must trap on INT_MIN / -1.

func @do_div(%a: i32, %b: i32) -> i32 cc "c" noinline nounwind {
.entry:
    %q = div_s.i32 %a, %b
    ret %q
}

export func @main() -> i32 cc "c" nounwind {
.entry:
    %r = call @do_div(-2147483648, -1)
    ret 0
}
