; MODE: HIR
; EXPECT_RET: 39
.target "x86_64-unknown-linux-gnu"

.proc export @main () : i32, cc "c", nounwind
entry:
    %u64_max = const.i64 -1
    %a = zext.i128 %u64_max
    %b = add.i128 %a, 10
    %slot = alloca i128, align 16
    store.i128 %b, %slot, align 16
    %b_reloaded = load.i128 %slot, align 16
    %lo1 = trunc.i64 %b_reloaded
    %hi1_128 = shr.i128 %b_reloaded, 64
    %hi1 = trunc.i64 %hi1_128
    %k1 = cmp_eq.i64 %lo1, 9
    %k2 = cmp_eq.i64 %hi1, 1
    %c = sub.i128 %b_reloaded, 20
    %lo2 = trunc.i64 %c
    %hi2_128 = shr.i128 %c, 64
    %hi2 = trunc.i64 %hi2_128
    %k3 = cmp_eq.i64 %lo2, -11
    %k4 = cmp_eq.i64 %hi2, 0
    %neg1 = sext.i128 %u64_max
    %w = add.i128 %neg1, 40
    %w32 = trunc.i32 %w
    %m1 = and.i8 %k1, %k2
    %m2 = and.i8 %k3, %k4
    %ok = and.i8 %m1, %m2
    br %ok, done(%w32), fail
done (%res: i32):
    ret %res
fail:
    trap
.endproc
