; MODE: HIR
; Regression for pre-release audit: aggregate `, memory` option must force indirect
; passing and hidden-sret return across non-x86-64 ABIs (here AAPCS64).
; EXPECT_SIG: @take_mem (ptr) : i32
; EXPECT_SIG: @ret_mem (ptr, i32) : void
; EXPECT_LIR_CONTAINS: sret_x8
; EXPECT_LIR_FORBIDS: byval
; EXPECT_LIR_FORBIDS: retbuf
.target "aarch64-unknown-linux-gnu"

.type @SmallMem, struct, memory
    .field i32
    .field i32
.endtype

.proc export @take_mem (%s: byval(@SmallMem)) : i32, cc "c", nounwind
entry:
    %p0 = field_ptr @SmallMem, %s, 0
    %p1 = field_ptr @SmallMem, %s, 1
    %a  = load.i32 %p0, align 4
    %b  = load.i32 %p1, align 4
    %r  = add.i32 %a, %b
    ret %r
.endproc

.proc export @ret_mem (%out: retbuf(@SmallMem), %x: i32) : void, cc "c", nounwind
entry:
    %p0 = field_ptr @SmallMem, %out, 0
    %p1 = field_ptr @SmallMem, %out, 1
    store.i32 %x, %p0, align 4
    store.i32 %x, %p1, align 4
    ret
.endproc
