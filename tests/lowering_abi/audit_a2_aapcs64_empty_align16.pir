; MODE: HIR
; Regression for Audit A2: Linux AAPCS64 empty zero-size align-16 struct must NOT
; insert a bogus GP padding register before the next argument.
; EXPECT_SIG: @f_empty_al16 (i32, i64) : i64
; EXPECT_LIR_FORBIDS: byval
.target "aarch64-unknown-linux-gnu"

.type @EmptyAl16, struct
    .field array(0, i128)
.endtype

.proc export @f_empty_al16 (%x: i32, %e: byval(@EmptyAl16), %y: i64) : i64, cc "c", nounwind
entry:
    %sx = sext.i64 %x
    %r = add.i64 %sx, %y
    ret %r
.endproc
