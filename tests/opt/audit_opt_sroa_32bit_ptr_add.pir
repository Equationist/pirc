; OPT_LEVEL: -O3
; EXPECT_LIR_FORBIDS: ptr_add.i64
; EXPECT_LIR_FORBIDS: call @memcpy
; EXPECT_LIR_FORBIDS: alloca.ptr
; EXPECT_LIR_CONTAINS: ptr_add.i32
; EXPECT_RET: 0
; Regression (B3): run_sroa_once bulk memcpy splitting at -O3 must emit pointer
; index arithmetic matching target->ptr_bytes (ptr_add.i32 on 32-bit targets),
; never hardcoded ptr_add.i64.

.target "riscv32-unknown-elf"

.data export @src_quad, align 4
    .i32 11
    .i32 22
    .i32 33
    .i32 44
.enddata

.proc extern @memcpy (%dst: ptr, %src: ptr, %n: i32) : ptr, cc "c"

.proc @sroa_copy_sum (%k: i32) : i32, cc "c", noinline
entry:
    %buf = alloca.ptr 16, align 4
    %src = addr @src_quad
    call @memcpy(%buf, %src, 16) [nounwind]
    %p1  = ptr_add.i32 %buf, 4
    %p2  = ptr_add.i32 %buf, 8
    %p3  = ptr_add.i32 %buf, 12
    %v0  = load.i32 %buf, align 4
    %v1  = load.i32 %p1, align 4
    %v2  = load.i32 %p2, align 4
    %v3  = load.i32 %p3, align 4
    %s01 = add.i32 %v0, %v1
    %s23 = add.i32 %v2, %v3
    %s   = add.i32 %s01, %s23
    %res = add.i32 %s, %k
    ret %res
.endproc

.proc export @main () : i32, cc "c"
entry:
    %r = call @sroa_copy_sum(5)
    %ok = cmp_eq.i32 %r, 115
    br %ok, pass, fail
pass:
    ret 0
fail:
    ret 1
.endproc
