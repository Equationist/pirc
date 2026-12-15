; Regression (R2 BUG-5): typed undef.<T> must round-trip losslessly in both
; non-variadic and variadic operand slots without printing illegal `: <T>`.

.proc extern @varfn (%n: i32, ...) : i32, cc "c"

.proc export @main (%p: ptr(1)) : i32
entry:
    %a = const.i32 5
    %b = select.i32 1, %a, undef.i32
    %q = select.ptr(1) 1, %p, undef.ptr(1)
    %c = call @varfn(%b, undef.i32, undef.f64)
    jmp next(undef.v4i32, %c)
next (%v: v4i32, %r: i32):
    ret %r
.endproc
