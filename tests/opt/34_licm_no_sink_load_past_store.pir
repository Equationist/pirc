// OPT_LEVEL: -O2
// EXPECT_RET: 72
// Regression (OPT-12): licm_try_sink_past_inner_loop must not sink a preheader
// load past an aliasing store, memory barrier, or call in either the preheader
// block itself or inside the bypassed loop.

func @clob(%p: ptr) -> void noinline nounwind {
.entry:
    store.i32 99, %p, align 4
    ret
}

func @test_pre_store(%arr: ptr, %n: i32) -> i32 noinline nounwind {
.entry:
    %v = load.i32 %arr, align 4
    store.i32 99, %arr, align 4
    jmp .lp(0, 0)
.lp(%i: i32, %acc: i32):
    %lc = cmp_lt_s.i32 %i, %n
    br %lc, .body, .after
.body:
    %acc2 = add.i32 %acc, %i [wrap]
    %i2 = add.i32 %i, 1 [wrap]
    jmp .lp(%i2, %acc2)
.after:
    %out = add.i32 %v, %acc [wrap]
    ret %out
}

func @test_pre_call(%arr: ptr, %n: i32) -> i32 noinline nounwind {
.entry:
    %v = load.i32 %arr, align 4
    call @clob(%arr)
    jmp .lp(0, 0)
.lp(%i: i32, %acc: i32):
    %lc = cmp_lt_s.i32 %i, %n
    br %lc, .body, .after
.body:
    %acc2 = add.i32 %acc, %i [wrap]
    %i2 = add.i32 %i, 1 [wrap]
    jmp .lp(%i2, %acc2)
.after:
    %out = add.i32 %v, %acc [wrap]
    ret %out
}

func @test_loop_store(%arr: ptr, %n: i32) -> i32 noinline nounwind {
.entry:
    %v = load.i32 %arr, align 4
    jmp .lp(0, 0)
.lp(%i: i32, %acc: i32):
    %lc = cmp_lt_s.i32 %i, %n
    br %lc, .body, .after
.body:
    store.i32 99, %arr, align 4
    %acc2 = add.i32 %acc, %i [wrap]
    %i2 = add.i32 %i, 1 [wrap]
    jmp .lp(%i2, %acc2)
.after:
    %out = add.i32 %v, %acc [wrap]
    ret %out
}

func @test_loop_call(%arr: ptr, %n: i32) -> i32 noinline nounwind {
.entry:
    %v = load.i32 %arr, align 4
    jmp .lp(0, 0)
.lp(%i: i32, %acc: i32):
    %lc = cmp_lt_s.i32 %i, %n
    br %lc, .body, .after
.body:
    call @clob(%arr)
    %acc2 = add.i32 %acc, %i [wrap]
    %i2 = add.i32 %i, 1 [wrap]
    jmp .lp(%i2, %acc2)
.after:
    %out = add.i32 %v, %acc [wrap]
    ret %out
}

export func @main() -> i32 cc "c" nounwind {
.entry:
    %arr = alloca [1 x i32]
    store.i32 17, %arr, align 4
    %r1 = call @test_pre_store(%arr, 2)
    store.i32 17, %arr, align 4
    %r2 = call @test_pre_call(%arr, 2)
    store.i32 17, %arr, align 4
    %r3 = call @test_loop_store(%arr, 2)
    store.i32 17, %arr, align 4
    %r4 = call @test_loop_call(%arr, 2)
    %s1 = add.i32 %r1, %r2 [wrap]
    %s2 = add.i32 %r3, %r4 [wrap]
    %sum = add.i32 %s1, %s2 [wrap]
    ret %sum
}
