; EXPECT_RET: 0
; Regression test for Bug 1: shrink-wrapping must shift MJTable::default_blk
; (and include default_blk in predecessor / block-0 entry checks) on ARM64,
; x86-64, and RV64.
.target "aarch64-apple-darwin"

.proc @slow_helper (%x: i32) : i32, nounwind, noinline
entry:
    %t = mul.i32 %x, 3
    %r = add.i32 %t, 7
    ret %r
.endproc

.proc @sw_shrinkwrap (%x: i32, %k: i32) : i32, nounwind, noinline
entry:
    %is_fast = cmp_eq.i32 %x, 0
    br %is_fast, fast_ret, slow_path
fast_ret:
    ret 11
slow_path:
    %h = call @slow_helper(%x)
    switch.i32 %k, def
        .case 0, c0
        .case 1, c1
        .case 2, c2
        .case 3, c3
        .case 4, c4
        .case 5, c5
        .case 6, c6
        .case 7, c7
    .endswitch
c0:
    %r0 = add.i32 %h, 100
    ret %r0
c1:
    %r1 = add.i32 %h, 200
    ret %r1
c2:
    %r2 = add.i32 %h, 300
    ret %r2
c3:
    %r3 = add.i32 %h, 400
    ret %r3
c4:
    %r4 = add.i32 %h, 500
    ret %r4
c5:
    %r5 = add.i32 %h, 600
    ret %r5
c6:
    %r6 = add.i32 %h, 700
    ret %r6
c7:
    %r7 = add.i32 %h, 800
    ret %r7
def:
    %rd = add.i32 %h, 999
    ret %rd
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    ; Fast path (x == 0)
    %f0 = call @sw_shrinkwrap(0, 0)
    %ok0 = cmp_eq.i32 %f0, 11
    br %ok0, t1, fail(1)
t1:
    %f1 = call @sw_shrinkwrap(0, 99)
    %ok1 = cmp_eq.i32 %f1, 11
    br %ok1, t2, fail(2)
t2:
    ; Slow path in-range switch cases (x = 4 -> helper(4) = 19)
    %s0 = call @sw_shrinkwrap(4, 0)
    %ok2 = cmp_eq.i32 %s0, 119
    br %ok2, t3, fail(3)
t3:
    %s3 = call @sw_shrinkwrap(4, 3)
    %ok3 = cmp_eq.i32 %s3, 419
    br %ok3, t4, fail(4)
t4:
    %s7 = call @sw_shrinkwrap(4, 7)
    %ok4 = cmp_eq.i32 %s7, 819
    br %ok4, t5, fail(5)
t5:
    ; Slow path out-of-range switch values hitting MJTable::default_blk
    %d0 = call @sw_shrinkwrap(4, -1)
    %ok5 = cmp_eq.i32 %d0, 1018
    br %ok5, t6, fail(6)
t6:
    %d1 = call @sw_shrinkwrap(4, 8)
    %ok6 = cmp_eq.i32 %d1, 1018
    br %ok6, t7, fail(7)
t7:
    %d2 = call @sw_shrinkwrap(4, 12345)
    %ok7 = cmp_eq.i32 %d2, 1018
    br %ok7, pass, fail(8)
pass:
    ret 0
fail (%code: i32):
    ret %code
.endproc
