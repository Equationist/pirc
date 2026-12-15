.target "aarch64-apple-darwin"

.proc @bad_imm_i8 () : i8
entry:
    %v = const.i8 300
    ret %v
.endproc
