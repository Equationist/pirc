.target "aarch64-apple-darwin"

.proc export @in_custom_sec (%x: i32) : i32, cc "c", section "__TEXT,__mycode"
entry:
    %y = add.i32 %x, 7
    ret %y
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %r = call @in_custom_sec(35)
    %ok = cmp_eq.i32 %r, 42
    %rc = select.i32 %ok, 0, 1
    ret %rc
.endproc
