; EXPECT_OUT: -1.00 2.00 1.00 -2.00 1.00 -1.00 -1.00 2.00 -3.00 4.00 1.00 6.00 3.00 4.00
; Regression test for 2-source v2f32 and general 2-source v4f32 shuffles
; (especially x86-64 SSE2 register lowering via unpcklps / shufps+pshufd).
.target "x86_64-unknown-linux-gnu"

.rodata @fmt, align 1
    .bytes "%.2f %.2f %.2f %.2f %.2f %.2f %.2f %.2f %.2f %.2f %.2f %.2f %.2f %.2f\n", 0
.enddata

.proc extern @printf (%fmt: ptr, ...) : i32, cc "c"

.proc @shuf_v2 (%a: v2f32, %b: v2f32, %out: ptr) : void, cc "c", noinline
entry:
    %s0 = shuffle.v2f32 %a, %b [2, 1]
    %s1 = shuffle.v2f32 %a, %b [0, 3]
    %s2 = shuffle.v2f32 %a, %b [0, 2]
    %p0 = ptr_add.i64 %out, 0 [inbounds]
    %p1 = ptr_add.i64 %out, 8 [inbounds]
    %p2 = ptr_add.i64 %out, 16 [inbounds]
    store.v2f32 %s0, %p0, align 8
    store.v2f32 %s1, %p1, align 8
    store.v2f32 %s2, %p2, align 8
    ret
.endproc

.proc @shuf_v4 (%a: v4f32, %b: v4f32, %out: ptr) : void, cc "c", noinline
entry:
    %s0 = shuffle.v4f32 %a, %b [4, 1, 6, 3]
    %s1 = shuffle.v4f32 %a, %b [0, 5, 2, 3]
    %p0 = ptr_add.i64 %out, 0 [inbounds]
    %p1 = ptr_add.i64 %out, 16 [inbounds]
    store.v4f32 %s0, %p0, align 16
    store.v4f32 %s1, %p1, align 16
    ret
.endproc

.proc export @main () : i32
entry:
    %b2a = alloca.ptr 8, align 8
    %b2b = alloca.ptr 8, align 8
    %o2  = alloca.ptr 24, align 8
    store.f32 1.0, %b2a, align 4
    %b2a1 = ptr_add.i64 %b2a, 4 [inbounds]
    store.f32 2.0, %b2a1, align 4
    store.f32 -1.0, %b2b, align 4
    %b2b1 = ptr_add.i64 %b2b, 4 [inbounds]
    store.f32 -2.0, %b2b1, align 4
    %v2a = load.v2f32 %b2a, align 8
    %v2b = load.v2f32 %b2b, align 8
    call @shuf_v2(%v2a, %v2b, %o2)

    %b4a = alloca.ptr 16, align 16
    %b4b = alloca.ptr 16, align 16
    %o4  = alloca.ptr 32, align 16
    store.f32 1.0, %b4a, align 4
    %b4a1 = ptr_add.i64 %b4a, 4 [inbounds]
    store.f32 2.0, %b4a1, align 4
    %b4a2 = ptr_add.i64 %b4a, 8 [inbounds]
    store.f32 3.0, %b4a2, align 4
    %b4a3 = ptr_add.i64 %b4a, 12 [inbounds]
    store.f32 4.0, %b4a3, align 4
    store.f32 -1.0, %b4b, align 4
    %b4b1 = ptr_add.i64 %b4b, 4 [inbounds]
    store.f32 6.0, %b4b1, align 4
    %b4b2 = ptr_add.i64 %b4b, 8 [inbounds]
    store.f32 -3.0, %b4b2, align 4
    %b4b3 = ptr_add.i64 %b4b, 12 [inbounds]
    store.f32 8.0, %b4b3, align 4
    %v4a = load.v4f32 %b4a, align 16
    %v4b = load.v4f32 %b4b, align 16
    call @shuf_v4(%v4a, %v4b, %o4)

    %r0  = load.f32 %o2, align 4
    %o21 = ptr_add.i64 %o2, 4 [inbounds]
    %r1  = load.f32 %o21, align 4
    %o22 = ptr_add.i64 %o2, 8 [inbounds]
    %r2  = load.f32 %o22, align 4
    %o23 = ptr_add.i64 %o2, 12 [inbounds]
    %r3  = load.f32 %o23, align 4
    %o24 = ptr_add.i64 %o2, 16 [inbounds]
    %r4  = load.f32 %o24, align 4
    %o25 = ptr_add.i64 %o2, 20 [inbounds]
    %r5  = load.f32 %o25, align 4

    %r6  = load.f32 %o4, align 4
    %o41 = ptr_add.i64 %o4, 4 [inbounds]
    %r7  = load.f32 %o41, align 4
    %o42 = ptr_add.i64 %o4, 8 [inbounds]
    %r8  = load.f32 %o42, align 4
    %o43 = ptr_add.i64 %o4, 12 [inbounds]
    %r9  = load.f32 %o43, align 4
    %o44 = ptr_add.i64 %o4, 16 [inbounds]
    %r10 = load.f32 %o44, align 4
    %o45 = ptr_add.i64 %o4, 20 [inbounds]
    %r11 = load.f32 %o45, align 4
    %o46 = ptr_add.i64 %o4, 24 [inbounds]
    %r12 = load.f32 %o46, align 4
    %o47 = ptr_add.i64 %o4, 28 [inbounds]
    %r13 = load.f32 %o47, align 4

    %f = addr @fmt
    call @printf(%f, %r0, %r1, %r2, %r3, %r4, %r5, %r6, %r7, %r8, %r9, %r10, %r11, %r12, %r13)
    ret 0
.endproc
