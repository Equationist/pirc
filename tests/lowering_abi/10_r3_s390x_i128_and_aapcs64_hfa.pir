; MODE: HIR
; EXPECT_SIG: @take_i128_ret (ptr, ptr) : void
; EXPECT_SIG: @ret_i128_3gp_i128 (ptr, i64, i64, i64, ptr) : void
; EXPECT_LIR_CONTAINS: ptr_add.i64 %p, 8
; EXPECT_LIR_FORBIDS: ptr_add.i64 %p, 16
; EXPECT_LIR_FORBIDS: i128
.target "s390x-unknown-linux-gnu"

.type @SI128, struct
    .field i8
    .field i128
.endtype
.type @SV128, struct
    .field i8
    .field v4i32
.endtype

.proc export @take_i128_ret (%a: i128) : i128, cc "c", nounwind
entry:
    ret %a
.endproc

.proc export @ret_i128_3gp_i128 (%a0: i64, %a1: i64, %a2: i64, %x: i128) : i128, cc "c", nounwind
entry:
    %s0 = add.i64 %a0, %a1
    %s1 = add.i64 %s0, %a2
    %sw = zext.i128 %s1
    %r = add.i128 %x, %sw
    ret %r
.endproc

.proc export @off_si128 (%p: ptr) : ptr, cc "c", nounwind
entry:
    %f = field_ptr @SI128, %p, 1
    ret %f
.endproc

.proc export @off_sv128 (%p: ptr) : ptr, cc "c", nounwind
entry:
    %f = field_ptr @SV128, %p, 1
    ret %f
.endproc
