; MODE: HIR
; Regression for pre-release audit: PPC32 ZST byval(@Empty) passes 0 ABI arguments
; and `, memory` retbuf forces indirect sret return.
; EXPECT_SIG: @ppc32_zst (i32, i32) : i32
; EXPECT_SIG: @ppc32_mem_ret (ptr, i32) : void
; EXPECT_LIR_FORBIDS: byval
; EXPECT_LIR_FORBIDS: retbuf
.target "powerpc-unknown-linux-gnu"

.type @Empty, struct
.endtype

.type @Mem4, struct, memory
    .field i32
.endtype

.proc export @ppc32_zst (%a: i32, %e: byval(@Empty), %b: i32) : i32, cc "c", nounwind
entry:
    %r = add.i32 %a, %b
    ret %r
.endproc

.proc export @ppc32_mem_ret (%out: retbuf(@Mem4), %x: i32) : void, cc "c", nounwind
entry:
    %p = field_ptr @Mem4, %out, 0
    store.i32 %x, %p, align 4
    ret
.endproc
