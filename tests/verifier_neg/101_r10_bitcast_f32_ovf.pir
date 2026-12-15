.target "aarch64-apple-darwin"

.proc export @main () : i32
entry:
    %x = bitcast.i32 1e50: f32
    ret %x
.endproc
