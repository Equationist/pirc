; MODE: HIR
; Regression for B4 Bug #2 (lower.c:pir_emit_ptr_add_const):
; preserve non-zero ptr<N> address space when splitting wide/SIMD loads.
; EXPECT_LIR_CONTAINS: ptr(1)
; EXPECT_LIR_CONTAINS: ptr_add.i16
.target "avr-unknown-elf"

.proc export @rd_i32_as1 (%p: ptr(1)) : i32, cc "c", nounwind
entry:
    %v = load.i32 %p, align 1
    ret %v
.endproc

.proc export @rd_v2i32_as1 (%p: ptr(1)) : i32, cc "c", nounwind
entry:
    %v = load.v2i32 %p, align 1
    %e = extract.v2i32 %v, 1
    ret %e
.endproc
