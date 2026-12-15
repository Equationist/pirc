; Regression for B7: Thumb-1 mul.i32 [trap_s] and [trap_u] non-overflowing edge cases.
.target "thumbv6m-none-eabi"

.proc @mul_s (%a: i32, %b: i32) : i32, nounwind, noinline
entry:
    %r = mul.i32 %a, %b [trap_s]
    ret %r
.endproc

.proc @mul_u (%a: i32, %b: i32) : i32, nounwind, noinline
entry:
    %r = mul.i32 %a, %b [trap_u]
    ret %r
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %r1 = call @mul_s(46340: i32, 46340: i32)
    %ok1 = cmp_eq.i32 %r1, 2147395600
    br %ok1, t2, f1
f1:
    ret 1
t2:
    %r2 = call @mul_s(-46340: i32, 46340: i32)
    %ok2 = cmp_eq.i32 %r2, -2147395600
    br %ok2, t3, f2
f2:
    ret 2
t3:
    %r3 = call @mul_s(-2147483648: i32, 1: i32)
    %ok3 = cmp_eq.i32 %r3, -2147483648
    br %ok3, t4, f3
f3:
    ret 3
t4:
    %r4 = call @mul_u(65535: i32, 65535: i32)
    %ok4 = cmp_eq.i32 %r4, -131071
    br %ok4, t5, f4
f4:
    ret 4
t5:
    %r5 = call @mul_u(0: i32, -1: i32)
    %ok5 = cmp_eq.i32 %r5, 0
    br %ok5, ok, f5
f5:
    ret 5
ok:
    ret 0
.endproc
