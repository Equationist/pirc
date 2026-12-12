// Regression: native tailcalls with stack arguments (7+ GP args on x86-64, 9+ on ARM64)
// must preserve argument values and execute in constant stack space.
sig @Rec9Sig = (i64, i64, i64, i64, i64, i64, i64, i64, i64) -> i64 cc "internal" nounwind

func @rec9(%n: i64, %a1: i64, %a2: i64, %a3: i64, %a4: i64, %a5: i64, %a6: i64, %a7: i64, %acc: i64) -> i64 cc "internal" nounwind noinline {
.entry:
    %done = cmp_le_s.i64 %n, 0
    br %done, .done, .step
.done:
    %s1 = add.i64 %a1, %a2
    %s2 = add.i64 %a3, %a4
    %s3 = add.i64 %a5, %a6
    %s4 = add.i64 %a7, %acc
    %s12 = add.i64 %s1, %s2
    %s34 = add.i64 %s3, %s4
    %tot = add.i64 %s12, %s34
    ret %tot
.step:
    %n1 = sub.i64 %n, 1
    %acc1 = add.i64 %acc, %n
    %a7_1 = add.i64 %a7, 1
    tailcall @rec9(%n1, %a1, %a2, %a3, %a4, %a5, %a6, %a7_1, %acc1)
}

func @rec9_ind(%n: i64, %a1: i64, %a2: i64, %a3: i64, %a4: i64, %a5: i64, %a6: i64, %a7: i64, %acc: i64) -> i64 cc "internal" nounwind noinline {
.entry:
    %done = cmp_le_s.i64 %n, 0
    br %done, .done, .step
.done:
    %r = add.i64 %a7, %acc
    ret %r
.step:
    %n1 = sub.i64 %n, 1
    %acc1 = add.i64 %acc, %a6
    %fp = addr @rec9_ind
    tailcall_indirect @Rec9Sig, %fp(%n1, %a1, %a2, %a3, %a4, %a5, %a6, %a7, %acc1)
}

export func @main() -> i32 cc "c" {
.entry:
    // rec9(10, 1,2,3,4,5,6, 0, 0) = (1+2+3+4+5+6) + 10 + 55 = 86
    %r1 = call @rec9(10, 1, 2, 3, 4, 5, 6, 0, 0)
    // rec9_ind(5, 0,0,0,0,0, 3, 4, 0) = 4 + 15 = 19
    %r2 = call @rec9_ind(5, 0, 0, 0, 0, 0, 3, 4, 0)
    %ok1 = cmp_eq.i64 %r1, 86
    %ok2 = cmp_eq.i64 %r2, 19
    %ok  = and.i8 %ok1, %ok2
    %ret = select.i32 %ok, 0, 1
    ret %ret
}
