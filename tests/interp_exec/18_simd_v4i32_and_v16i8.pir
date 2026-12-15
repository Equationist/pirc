; MODE: LIR
; REQUIRES_SIMD: 128
; EXPECT_RET: 58
.target "x86_64-unknown-linux-gnu"

.proc export @main () : i32, cc "c", nounwind
entry:
    %va = splat.v4i32 10
    %va1 = insert.v4i32 %va, 5, 0
    %va2 = insert.v4i32 %va1, 20, 2
    %vb = splat.v4i32 3
    %sum = add.v4i32 %va2, %vb
    %lim = splat.v4i32 15
    %mask = cmp_lt_s.v4i32 %sum, %lim
    %ch = select.v4i32 %mask, %sum, %lim
    %e0 = extract.v4i32 %ch, 0
    %e1 = extract.v4i32 %ch, 1
    %e2 = extract.v4i32 %ch, 2
    %e3 = extract.v4i32 %ch, 3
    %t1 = add.i32 %e0, %e1
    %t2 = add.i32 %e2, %e3
    %t3 = add.i32 %t1, %t2
    %b1 = splat.v16i8 4
    %b2 = splat.v16i8 5
    %bsum = add.v16i8 %b1, %b2
    %lane7 = extract.v16i8 %bsum, 7
    %l7_i32 = zext.i32 %lane7
    %res = add.i32 %t3, %l7_i32
    ret %res
.endproc
