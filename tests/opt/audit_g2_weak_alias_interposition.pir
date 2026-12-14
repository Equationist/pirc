// OPT_LEVEL: -O2
// EXPECT_LIR_CONTAINS: call @wfn(
// EXPECT_LIR_CONTAINS: call @memcpy(
// EXPECT_LIR_CONTAINS: store.i32 111
// EXPECT_LIR_CONTAINS: load.i32 @exp_b
// Regression: weak aliases and weak globals are link-time interposable.
// Passes must not inline weak function aliases, promote memcpy from weak data aliases,
// hoist conditional loads from weak data aliases, or treat weak globals/aliases as
// MUST-alias or NO-alias with distinct symbols.

target "x86_64-unknown-linux-gnu"

type @Arr16 = [16 x i64]

func @bar(%x: i32) -> i32 {
.entry:
    %r = add.i32 %x, 1 [wrap]
    ret %r
}
weak @wfn = alias @bar

@ro = data @Arr16 = zeroinit, align 8
weak @wro = alias @ro

weak @weak_a = data i32 = 1
export @exp_b = data i32 = 2
weak @walias_b = alias @exp_b

extern func @memcpy(%d: ptr, %s: ptr, %n: i64) -> ptr cc "c"
extern func @mutate() -> void cc "c"

export func @caller_weak_fn(%x: i32) -> i32 cc "c" {
.entry:
    %r = call @wfn(%x)
    ret %r
}

export func @caller_weak_dse_ro(%idx: i64) -> i64 cc "c" {
.entry:
    %a = alloca.ptr 128, align 8
    %s = addr @wro
    call @memcpy(%a, %s, 128)
    call @mutate()
    %p = ptr_add.i64 %a, %idx
    %v = load.i64 %p, align 8
    ret %v
}

export func @caller_weak_disjoint() -> i32 cc "c" {
.entry:
    store.i32 111, @weak_a, align 4
    %v = load.i32 @exp_b, align 4
    store.i32 222, @weak_a, align 4
    ret %v
}

export func @caller_weak_must() -> i32 cc "c" {
.entry:
    store.i32 111, @walias_b, align 4
    %v = load.i32 @exp_b, align 4
    ret %v
}
