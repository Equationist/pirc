// OPT_LEVEL: -O2
// EXPECT_LIR_CONTAINS: tailcall @rec7
// Regression: guaranteed tailcalls whose stack arguments fit within the caller's
// incoming stack-argument area must stay native tailcalls on x86-64 and ARM64.
target "x86_64-unknown-linux-gnu"

func @rec7(%n: i64, %a1: i64, %a2: i64, %a3: i64, %a4: i64, %a5: i64, %acc: i64) -> i64 cc "internal" nounwind noinline {
.entry:
    %done = cmp_le_s.i64 %n, 0
    br %done, .ret_bb, .step
.ret_bb:
    %s1 = add.i64 %a1, %a2
    %s2 = add.i64 %a3, %a4
    %s3 = add.i64 %s1, %s2
    %s4 = add.i64 %s3, %a5
    %res = add.i64 %s4, %acc
    ret %res
.step:
    %n1 = sub.i64 %n, 1
    %acc1 = add.i64 %acc, %n
    tailcall @rec7(%n1, %a1, %a2, %a3, %a4, %a5, %acc1)
}

export func @main() -> i32 cc "c" {
.entry:
    %r = call @rec7(10, 1, 2, 3, 4, 5, 0)
    %r32 = trunc.i32 %r
    ret %r32
}
