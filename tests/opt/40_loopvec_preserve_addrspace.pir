// OPT_LEVEL: -O2
// EXPECT_LIR_CONTAINS: load.v4i32
// EXPECT_LIR_CONTAINS: store.v4i32
// EXPECT_LIR_CONTAINS: store.ptr<1>
// Regression (R3 Bug 2): loop_vec must preserve non-zero pointer addrspace
// across pre-adjusted base, vector loop pointers, loads, and stores.
target "x86_64-unknown-linux-gnu"

export func @test(%a: ptr<1> noalias, %out: ptr noalias, %n: i64) -> void {
.entry:
    %init_p = ptr_add.i64 %a, -4
    store.ptr<1> %init_p, %out, align 8
    jmp .h(1)
.h(%i: i64):
    %c = cmp_lt_s.i64 %i, %n
    br %c, .b, .e
.b:
    %adj = sub.i64 %i, 1 [wrap]
    %off = shl.i64 %adj, 2 [mask]
    %p = ptr_add.i64 %a, %off
    %v = load.i32 %p, align 4
    %v1 = add.i32 %v, 1 [wrap]
    store.i32 %v1, %p, align 4
    %i1 = add.i64 %i, 1 [wrap]
    jmp .h(%i1)
.e:
    ret
}
