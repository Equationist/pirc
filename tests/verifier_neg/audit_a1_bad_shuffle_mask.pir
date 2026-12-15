; Expected failure: shuffle mask index out of bounds.
.target "x86_64-unknown-linux-gnu"

.proc export @bad_shuffle (%a: v4i32, %b: v4i32) : v4i32
entry:
    %r = shuffle.v4i32 %a, %b [0, 1, 2, 8]
    ret %r
.endproc
