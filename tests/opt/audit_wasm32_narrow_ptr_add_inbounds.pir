; OPT_LEVEL: -O2
; EXPECT_RET: 42
; Regression: ptr_add.i64 [inbounds] on 32-bit pointer targets (wasm32) must
; truncate offsets to 32-bit pointer width before bounds checking in interp.c
; and in alias.c (so wrapped offsets 4294967296 / 4294967292 do not fault
; inbounds or produce bogus PIR_ALIAS_NO under GVN/DSE).
.target "wasm32-unknown-unknown"

.proc @test_wrap (%p: ptr) : i32, cc "c", noinline
entry:
    store.i32 10, %p, align 4
    %p_wrap = ptr_add.i64 %p, 4294967296 [inbounds]
    store.i32 32, %p_wrap, align 4
    %v1 = load.i32 %p, align 4
    %p4 = ptr_add.i32 %p, 4 [inbounds]
    %p_back = ptr_add.i64 %p4, 4294967292 [inbounds]
    store.i32 10, %p_back, align 4
    %v2 = load.i32 %p, align 4
    %sum = add.i32 %v1, %v2
    ret %sum
.endproc

.proc export @main () : i32, cc "c"
entry:
    %buf = alloca.ptr 8, align 4
    %r = call @test_wrap(%buf)
    ret %r
.endproc
