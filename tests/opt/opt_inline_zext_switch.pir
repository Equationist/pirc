; OPT_LEVEL: -O3
; EXPECT_RET: 0
; EXPECT_LIR_FORBIDS: call @dispatch_zext
; EXPECT_LIR_FORBIDS: call @dispatch_tree
; Regression test: inline.c parameter-switch and constant-arg pruning look through
; zext/sext/trunc/copy conversions AND lowered binary decision trees of param branches
; (Ada Sort_Utilities.Sort pattern on both 64-bit switch.i64 and 32-bit lowered switches).

.target "aarch64-apple-darwin"

.proc @arm_heavy0 (%x: i32) : i32, cc "internal", noinline
entry:
    %r = add.i32 %x, 10
    ret %r
.endproc

.proc @arm_heavy1 (%x: i32) : i32, cc "internal", noinline
entry:
    %r = add.i32 %x, 20
    ret %r
.endproc

.proc @arm_heavy2 (%x: i32) : i32, cc "internal", noinline
entry:
    %r = add.i32 %x, 30
    ret %r
.endproc

.proc @arm_heavy3 (%x: i32) : i32, cc "internal", noinline
entry:
    %r = add.i32 %x, 40
    ret %r
.endproc

.proc @arm_heavy4 (%x: i32) : i32, cc "internal", noinline
entry:
    %r = add.i32 %x, 50
    ret %r
.endproc

; 1. switch.i64 on zext.i64 of i8 enum parameter.
.proc @dispatch_zext (%x: i32, %algo: i8) : i32, cc "internal"
entry:
    %cv = zext.i64 %algo
    switch.i64 %cv, def_arm
      .case 0, c0
      .case 1, c1
      .case 2, c2
      .case 3, c3
      .case 4, c4
    .endswitch
c0:
    %r0 = call @arm_heavy0(%x)
    ret %r0
c1:
    %r1 = call @arm_heavy1(%x)
    ret %r1
c2:
    %r2 = call @arm_heavy2(%x)
    ret %r2
c3:
    %r3 = call @arm_heavy3(%x)
    ret %r3
c4:
    %r4 = call @arm_heavy4(%x)
    ret %r4
def_arm:
    ret -1
.endproc

; 2. Lowered binary decision tree of br(cmp_lt_u.i32(zext.i32(%algo), const)).
.proc @dispatch_tree (%x: i32, %algo: i8) : i32, cc "internal"
entry:
    %cv = zext.i32 %algo
    %c2 = cmp_lt_u.i32 %cv, 2
    br %c2, lo, hi
lo:
    %c1 = cmp_lt_u.i32 %cv, 1
    br %c1, a0, a1
hi:
    %c3 = cmp_lt_u.i32 %cv, 3
    br %c3, a2, hi2
hi2:
    %c4 = cmp_lt_u.i32 %cv, 4
    br %c4, a3, a4
a0:
    %r0 = call @arm_heavy0(%x)
    ret %r0
a1:
    %r1 = call @arm_heavy1(%x)
    ret %r1
a2:
    %r2 = call @arm_heavy2(%x)
    ret %r2
a3:
    %r3 = call @arm_heavy3(%x)
    ret %r3
a4:
    %r4 = call @arm_heavy4(%x)
    ret %r4
.endproc

.proc @run_caller (%x: i32) : i32, cc "c", noinline
entry:
    %a = call @dispatch_zext(%x, 0)
    %b = call @dispatch_zext(%x, 4)
    %c = call @dispatch_tree(%x, 0)
    %d = call @dispatch_tree(%x, 4)
    %s1 = add.i32 %a, %b
    %s2 = add.i32 %c, %d
    %s = add.i32 %s1, %s2
    ret %s
.endproc

.proc export @main () : i32, cc "c"
entry:
    ; (5+10) + (5+50) + (5+10) + (5+50) = 140
    %r = call @run_caller(5)
    %ok = cmp_eq.i32 %r, 140
    %rv = select.i32 %ok, 0, 1
    ret %rv
.endproc
