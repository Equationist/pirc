; MODE: HIR
; EXPECT_RET: 44
.target "x86_64-unknown-linux-gnu"

.proc export @main () : i32, cc "c", nounwind
entry:
    %ten = const.i128 10
    %hi = shl.i128 %ten, 64
    %n = add.i128 %hi, 37
    %one = const.i128 1
    %d = shl.i128 %one, 64
    %qu = div_u.i128 %n, %d
    %ru = rem_u.i128 %n, %d
    %c1 = cmp_eq.i128 %qu, 10
    %c2 = cmp_eq.i128 %ru, 37
    %neg_n = sub.i128 0, %n
    %qs = div_s.i128 %neg_n, %d
    %rs = rem_s.i128 %neg_n, %d
    %c3 = cmp_eq.i128 %qs, -10
    %c4 = cmp_eq.i128 %rs, -37
    %m1 = and.i8 %c1, %c2
    %m2 = and.i8 %c3, %c4
    %ok = and.i8 %m1, %m2
    br %ok, done(%qu, %ru), fail
done (%q: i128, %r: i128):
    %s = add.i128 %q, %r
    %s32 = trunc.i32 %s
    %res = sub.i32 %s32, 3
    ret %res
fail:
    trap
.endproc
