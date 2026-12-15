; EXPECT_RET: 0
; Regression test for Audit D4 (regalloc.c: minst_clobbers_scratches):
; On ARM32, high GP register pressure forces spill slots through scratch r12/r11.
; Interleaving MI_T2_CMPI_SET / MI_T2_CMP_SELECT (with non-imm12 constants) and
; MI_T2_MUL_WIDE (64-bit multiply) must invalidate the intra-block spill-slot
; forwarding cache so subsequent reloads do NOT forward clobbered r12/r11 values.
.target "aarch64-apple-darwin"

.proc @arm32_spill_clobber (%a: i32, %b: i32, %c: i32, %d: i32) : i32, nounwind, noinline
entry:
    %v0 = add.i32 %a, 11
    %v1 = add.i32 %b, 23
    %v2 = add.i32 %c, 37
    %v3 = add.i32 %d, 41
    %v4 = xor.i32 %v0, %v1
    %v5 = add.i32 %v1, %v2
    %v6 = sub.i32 %v2, %v3
    %v7 = xor.i32 %v3, %v0
    %v8 = add.i32 %v4, %v5
    %v9 = add.i32 %v5, %v6
    %v10 = add.i32 %v6, %v7
    %v11 = add.i32 %v7, %v4
    %v12 = xor.i32 %v8, %v9
    %v13 = xor.i32 %v9, %v10
    %v14 = xor.i32 %v10, %v11
    %v15 = xor.i32 %v11, %v8
    %eq1 = cmp_eq.i32 %v0, 74565
    %s1 = select.i32 %eq1, 999, %v1
    %lt1 = cmp_lt_s.i32 %v2, 344865
    %s2 = select.i32 %lt1, %v3, 777
    %ne1 = cmp_ne.i32 %v4, 703710
    %z1 = zext.i32 %ne1
    %gt1 = cmp_gt_u.i32 %v5, 79225
    %z2 = zext.i32 %gt1
    %w0 = zext.i64 %v6
    %w1 = zext.i64 %v7
    %wp = mul.i64 %w0, %w1
    %whi = shr.i64 %wp, 32
    %wlo = trunc.i32 %wp
    %wh32 = trunc.i32 %whi
    %r0 = add.i32 %v0, %v1
    %r1 = add.i32 %v2, %v3
    %r2 = add.i32 %v4, %v5
    %r3 = add.i32 %v6, %v7
    %r4 = add.i32 %v8, %v9
    %r5 = add.i32 %v10, %v11
    %r6 = add.i32 %v12, %v13
    %r7 = add.i32 %v14, %v15
    %t0 = add.i32 %r0, %r1
    %t1 = add.i32 %r2, %r3
    %t2 = add.i32 %r4, %r5
    %t3 = add.i32 %r6, %r7
    %t4 = add.i32 %t0, %t1
    %t5 = add.i32 %t2, %t3
    %t6 = add.i32 %t4, %t5
    %t7 = add.i32 %s1, %s2
    %t8 = add.i32 %z1, %z2
    %t9 = add.i32 %wlo, %wh32
    %u0 = add.i32 %t6, %t7
    %u1 = add.i32 %t8, %t9
    %res = add.i32 %u0, %u1
    ret %res
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %r = call @arm32_spill_clobber(7, 13, 19, 29)
    %ok = cmp_eq.i32 %r, 298
    br %ok, pass, fail
fail:
    ret 1
pass:
    ret 0
.endproc
