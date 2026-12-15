; MODE: HIR
; EXPECT_SIG: @f_i128_1 (i64, i64, i64, i64) : i64
; EXPECT_SIG: @f_s16_1 (i64, i64, i64, i64) : i64
; EXPECT_LIR_FORBIDS: i128
; EXPECT_LIR_FORBIDS: byval
.target "aarch64-pc-windows-msvc"

.type @S16, struct, align 16
    .field i64
    .field i64
.endtype

.proc export @f_i128_1 (%a0: i64, %x: i128) : i64, cc "c", nounwind
entry:
    %lo = trunc.i64 %x
    %xh = shr.i128 %x, 64
    %hi = trunc.i64 %xh
    %s0 = add.i64 %a0, %lo
    %s1 = add.i64 %s0, %hi
    ret %s1
.endproc

.proc export @f_s16_1 (%a0: i64, %s: byval(@S16)) : i64, cc "c", nounwind
entry:
    %p0 = field_ptr @S16, %s, 0
    %p1 = field_ptr @S16, %s, 1
    %a = load.i64 %p0, align 8
    %b = load.i64 %p1, align 8
    %s0 = add.i64 %a0, %a
    %s1 = add.i64 %s0, %b
    ret %s1
.endproc
