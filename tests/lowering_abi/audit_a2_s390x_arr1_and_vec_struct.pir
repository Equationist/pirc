; MODE: HIR
; Regression for Audit A2: s390x 1-element float array struct passes in GP (i64),
; not FP (f64), matching SystemZ ABI.
; EXPECT_SIG: @f_arr1_f64 (i64) : f64
; EXPECT_LIR_FORBIDS: byval
.target "s390x-unknown-linux-gnu"

.type @Arr1D, struct
    .field array(1, f64)
.endtype

.proc export @f_arr1_f64 (%s: byval(@Arr1D)) : f64, cc "c", nounwind
entry:
    %pa = field_ptr @Arr1D, %s, 0
    %p0 = elem_ptr f64, %pa, 0
    %v = load.f64 %p0, align 8
    ret %v
.endproc
