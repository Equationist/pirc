; OPT_LEVEL: -O2
; EXPECT_RET: 0
; Regression (B2): gvn_is_ada_mod_select must NOT treat `and(other_cond, rv < 0)`
; as guaranteeing `select(cond, rv + K, rv) >= 0` unless `other_cond` is proven
; true whenever `rv < 0` (i.e. `cmp_ne(rv, 0)`).

.target "aarch64-apple-darwin"

.proc @bad_and_mod_select (%x: i32, %flag: i32) : i32, cc "c", noinline
entry:
    %rv   = rem_s.i32 %x, 10
    %lt0  = cmp_lt_s.i32 %rv, 0
    %fc   = cmp_ne.i32 %flag, 0
    %cond = and.i8 %fc, %lt0
    %add  = add.i32 %rv, 10
    %sel  = select.i32 %cond, %add, %rv
    %neg  = cmp_lt_s.i32 %sel, 0
    %r    = zext.i32 %neg
    ret %r
.endproc

.proc @valid_ada_mod_select (%x: i32) : i32, cc "c", noinline
entry:
    %rv   = rem_s.i32 %x, 10
    %ne0  = cmp_ne.i32 %rv, 0
    %lt0  = cmp_lt_s.i32 %rv, 0
    %cond = and.i8 %ne0, %lt0
    %add  = add.i32 %rv, 10
    %sel  = select.i32 %cond, %add, %rv
    ret %sel
.endproc

.proc export @main () : i32, cc "c"
entry:
    ; x = -3, flag = 0 => rv = -3, cond = 0, sel = -3 < 0 => must return 1
    %r1 = call @bad_and_mod_select(-3, 0)
    %ok1 = cmp_eq.i32 %r1, 1
    br %ok1, t2, fail
t2:
    ; x = -3, flag = 1 => rv = -3, cond = 1, sel = 7 >= 0 => must return 0
    %r2 = call @bad_and_mod_select(-3, 1)
    %ok2 = cmp_eq.i32 %r2, 0
    br %ok2, t3, fail
t3:
    ; Valid Ada mod: (-3) mod 10 = 7
    %r3 = call @valid_ada_mod_select(-3)
    %ok3 = cmp_eq.i32 %r3, 7
    br %ok3, pass, fail
pass:
    ret 0
fail:
    ret 1
.endproc
