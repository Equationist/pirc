; MODE: HIR
; TEST_SIMD_CAPS: 256, 128, 0
; EXPECT_RET: 73
.target "x86_64-unknown-linux-gnu"

.proc export @main () : i32, cc "c", nounwind
entry:
    %a = splat.v8i32 4
    %a1 = insert.v8i32 %a, -8, 0
    %a2 = insert.v8i32 %a1, 12, 5
    %sh = splat.v8i32 1
    %s = sar.v8i32 %a2, %sh
    %zero = splat.v8i32 0
    %neg_mask = cmp_lt_s.v8i32 %s, %zero
    %ten = splat.v8i32 10
    %cl = select.v8i32 %neg_mask, %ten, %s
    %e0 = extract.v8i32 %cl, 0
    %e1 = extract.v8i32 %cl, 1
    %e5 = extract.v8i32 %cl, 5
    %e7 = extract.v8i32 %cl, 7
    %p1 = add.i32 %e0, %e1
    %p2 = add.i32 %e5, %e7
    %s_i32 = add.i32 %p1, %p2
    %q1 = splat.v4i64 15
    %q2 = splat.v4i64 6
    %qx = xor.v4i64 %q1, %q2
    %q3 = extract.v4i64 %qx, 3
    %q3_32 = trunc.i32 %q3
    %vf = splat.v4f32 1.0
    %vi = bitcast.v4i32 %vf
    %bits0 = extract.v4i32 %vi, 0
    %bc_ok = cmp_eq.i32 %bits0, 1065353216
    br %bc_ok, done(%s_i32, %q3_32), fail
done (%x: i32, %y: i32):
    %t = add.i32 %x, %y
    %res = add.i32 %t, 44
    ret %res
fail:
    trap
.endproc
