; MODE: HIR
; Regression for pre-release audit: RV64 LP64D fixed i128 uses consecutive GP regs
; (leaving a7 free for a subsequent FP+GP MixDI struct), while `, memory` forces
; indirect passing and hidden sret return.
; EXPECT_SIG: @rv64_fixed_mix (i32, i64 stack_align 16, i64, i64 stack_align 16, i64, i64 stack_align 16, i64, f64, i32) : f64
; EXPECT_SIG: @rv64_mem_ret (ptr, i64) : void
; EXPECT_LIR_FORBIDS: byval
; EXPECT_LIR_FORBIDS: retbuf
.target "riscv64-unknown-linux-gnu"

.type @MixDI, struct
    .field f64
    .field i32
.endtype

.type @Mem8, struct, memory
    .field i64
.endtype

.proc export @rv64_fixed_mix (%tag: i32, %a: i128, %b: i128, %c: i128, %m: byval(@MixDI)) : f64, cc "c", nounwind
entry:
    %pd = field_ptr @MixDI, %m, 0
    %d  = load.f64 %pd, align 8
    %pk = field_ptr @MixDI, %m, 1
    %k  = load.i32 %pk, align 4
    %kf = sitofp.f64 %k
    %s  = fadd.f64 %d, %kf
    ret %s
.endproc

.proc export @rv64_mem_ret (%out: retbuf(@Mem8), %v: i64) : void, cc "c", nounwind
entry:
    %p = field_ptr @Mem8, %out, 0
    store.i64 %v, %p, align 8
    ret
.endproc
