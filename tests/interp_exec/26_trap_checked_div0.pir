; EXPECT_EXIT: 132
.target "x86_64-unknown-linux-gnu"

.proc export @main () : i32
entry:
    %r = div_s.i32 10, 0
    ret %r
.endproc
