; Regression for Issue 01: printing .f32 integer data items must convert directly
; to IEEE-754 binary32 without double rounding through binary64.
; EXPECT_RET: 42

.rodata @f32_pos, f32, align 4
    .f32 18014399583223809
.enddata

.rodata @f32_neg, f32, align 4
    .f32 -18014399583223809
.enddata

.rodata @f32_nzero, f32, align 4
    .f32 -0
.enddata

.proc export @main () : i32, cc "c"
entry:
    %xp = load.f32 @f32_pos, align 4
    %bp = bitcast.i32 %xp
    %ok1 = cmp_eq.i32 %bp, 0x5a800001
    br %ok1, check_neg, fail

check_neg:
    %xn = load.f32 @f32_neg, align 4
    %bn = bitcast.i32 %xn
    %ok2 = cmp_eq.i32 %bn, 0xda800001
    br %ok2, check_nzero, fail

check_nzero:
    %xz = load.f32 @f32_nzero, align 4
    %bz = bitcast.i32 %xz
    %ok3 = cmp_eq.i32 %bz, 0x80000000
    br %ok3, pass, fail

pass:
    ret 42

fail:
    ret 7
.endproc
