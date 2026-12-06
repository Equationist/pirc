// OPT_LEVEL: -O1
// EXPECT_RET: 0
// EXPECT_LIR_FORBIDS: alloca
// EXPECT_LIR_FORBIDS: select.i32
// EXPECT_LIR_FORBIDS: %tco_acc_
// EXPECT_LIR_CONTAINS: call @sum_rec
// EXPECT_LIR_CONTAINS: shl.i32
// Regression test: -O1 runs fast debug-friendly cleanup (mem2reg, constant folding,
// basic identities/power-of-2 shifts, DCE, basic CFG cleanup) while keeping
// self-recursion frames intact and avoiding diamond if-conversion / branch-range folding.

target "aarch64-apple-darwin"

func @mem2reg_and_ident(%x: i32) -> i32 noinline {
.entry:
    %slot = alloca i32, align 4
    %mul8 = mul.i32 %x, 8
    %plus0 = add.i32 %mul8, 0
    store.i32 %plus0, %slot, align 4
    %dead = sub.i32 %x, 99
    %v = load.i32 %slot, align 4
    ret %v
}

func @diamond_keep_branch(%cond: i8, %a: i32, %b: i32) -> i32 noinline {
.entry:
    br %cond, .t, .f

.t:
    %tv = add.i32 %a, 1 [wrap]
    jmp .merge(%tv)

.f:
    %fv = add.i32 %b, 2 [wrap]
    jmp .merge(%fv)

.merge(%res: i32):
    ret %res
}

func @sum_rec(%n: i32) -> i32 noinline {
.entry:
    %c = cmp_le_s.i32 %n, 0
    br %c, .base, .rec

.base:
    ret 0

.rec:
    %nm1 = sub.i32 %n, 1 [wrap]
    %sub_sum = call @sum_rec(%nm1)
    %tot = add.i32 %n, %sub_sum [wrap]
    ret %tot
}

export func @main() -> i32 cc "c" {
.entry:
    %r1 = call @mem2reg_and_ident(5)
    %r2 = call @diamond_keep_branch(1, 10, 20)
    %r3 = call @diamond_keep_branch(0, 10, 20)
    %r4 = call @sum_rec(5)
    // r1 = 40, r2 = 11, r3 = 22, r4 = 15 -> sum = 88
    %s1 = add.i32 %r1, %r2 [wrap]
    %s2 = add.i32 %s1, %r3 [wrap]
    %s3 = add.i32 %s2, %r4 [wrap]
    %diff = sub.i32 %s3, 88 [wrap]
    ret %diff
}
