// MODE: HIR
// EXTRA_FLAGS: --unwind=table
// Regression for LOW-12: --unwind=table preserves SSA dominance for pre-invoke values used in .catch.
// EXPECT_LIR_CONTAINS: @__pir_lsda_
// EXPECT_LIR_CONTAINS: @__pir_setjmp
// EXPECT_LIR_FORBIDS: invoke
target "aarch64-apple-darwin"

extern func @may_throw() -> i32 cc "c"

export func @test(%a: i32) -> i32 cc "c" {
.entry:
    %x = add.i32 %a, 10 [wrap]
    invoke @may_throw() then .ok(ret) unwind .catch(exn)

.ok(%v: i32):
    %r = add.i32 %v, %x [wrap]
    ret %r

.catch(%e: ptr):
    ret %x
}
