// EXPECT_RET: 0
// Regression test for Audit D4 (regalloc.c: minst_clobbers_scratches):
// On ARM32, high GP register pressure forces spill slots through scratch r12/r11.
// Interleaving MI_T2_CMPI_SET / MI_T2_CMP_SELECT (with non-imm12 constants) and
// MI_T2_MUL_WIDE (64-bit multiply) must invalidate the intra-block spill-slot
// forwarding cache so subsequent reloads do NOT forward clobbered r12/r11 values.
target "aarch64-apple-darwin"

func @arm32_spill_clobber(%a: i32, %b: i32, %c: i32, %d: i32) -> i32 noinline nounwind {
.entry:
    // Create 16 simultaneously live values to guarantee heavy spilling on ARM32 (10 GP regs).
    %v0  = add.i32 %a, 11 [wrap]
    %v1  = add.i32 %b, 23 [wrap]
    %v2  = add.i32 %c, 37 [wrap]
    %v3  = add.i32 %d, 41 [wrap]
    %v4  = xor.i32 %v0, %v1
    %v5  = add.i32 %v1, %v2 [wrap]
    %v6  = sub.i32 %v2, %v3 [wrap]
    %v7  = xor.i32 %v3, %v0
    %v8  = add.i32 %v4, %v5 [wrap]
    %v9  = add.i32 %v5, %v6 [wrap]
    %v10 = add.i32 %v6, %v7 [wrap]
    %v11 = add.i32 %v7, %v4 [wrap]
    %v12 = xor.i32 %v8, %v9
    %v13 = xor.i32 %v9, %v10
    %v14 = xor.i32 %v10, %v11
    %v15 = xor.i32 %v11, %v8

    // Non-imm12 comparisons (0x12345, 0x54321, 0xABCDE) trigger pick_tmp -> r12/r11 clobber
    // in MI_T2_CMPI_SET and MI_T2_CMP_SELECT.
    %eq1 = cmp_eq.i32 %v0, 0x12345
    %s1  = select.i32 %eq1, 999, %v1
    %lt1 = cmp_lt_s.i32 %v2, 0x54321
    %s2  = select.i32 %lt1, %v3, 777
    %ne1 = cmp_ne.i32 %v4, 0xABCDE
    %z1  = zext.i32 %ne1
    %gt1 = cmp_gt_u.i32 %v5, 0x13579
    %z2  = zext.i32 %gt1

    // 64-bit multiply exercises MI_T2_MUL_WIDE (umull/umlal).
    %w0 = zext.i64 %v6
    %w1 = zext.i64 %v7
    %wp = mul.i64 %w0, %w1 [wrap]
    %whi = shr.i64 %wp, 32
    %wlo = trunc.i32 %wp
    %wh32 = trunc.i32 %whi

    // Reload ALL 16 live values + computed values after the r12/r11-clobbering ops!
    %r0  = add.i32 %v0, %v1 [wrap]
    %r1  = add.i32 %v2, %v3 [wrap]
    %r2  = add.i32 %v4, %v5 [wrap]
    %r3  = add.i32 %v6, %v7 [wrap]
    %r4  = add.i32 %v8, %v9 [wrap]
    %r5  = add.i32 %v10, %v11 [wrap]
    %r6  = add.i32 %v12, %v13 [wrap]
    %r7  = add.i32 %v14, %v15 [wrap]
    %t0  = add.i32 %r0, %r1 [wrap]
    %t1  = add.i32 %r2, %r3 [wrap]
    %t2  = add.i32 %r4, %r5 [wrap]
    %t3  = add.i32 %r6, %r7 [wrap]
    %t4  = add.i32 %t0, %t1 [wrap]
    %t5  = add.i32 %t2, %t3 [wrap]
    %t6  = add.i32 %t4, %t5 [wrap]
    %t7  = add.i32 %s1, %s2 [wrap]
    %t8  = add.i32 %z1, %z2 [wrap]
    %t9  = add.i32 %wlo, %wh32 [wrap]
    %u0  = add.i32 %t6, %t7 [wrap]
    %u1  = add.i32 %t8, %t9 [wrap]
    %res = add.i32 %u0, %u1 [wrap]
    ret %res
}

export func @main() -> i32 cc "c" nounwind {
.entry:
    // Hand-verified expected result for (a=7, b=13, c=19, d=29):
    // v0=18, v1=36, v2=56, v3=70
    // v4=18^36=54, v5=92, v6=-14, v7=70^18=84
    // v8=146, v9=78, v10=70, v11=138
    // v12=146^78=220, v13=78^70=8, v14=70^138=204, v15=138^146=24
    // eq1=0 -> s1=36; lt1=1 -> s2=70; ne1=1 -> z1=1; gt1=0 -> z2=0
    // w0=0xFFFFFFF2, w1=84 -> wp = 0x53_FFFFFB68 -> wlo = -1176, wh32 = 83
    // r0=54, r1=126, r2=146, r3=70, r4=224, r5=208, r6=228, r7=228
    // t6 = 54+126+146+70+224+208+228+228 = 1284
    // t7 = 36+70 = 106; t8 = 1; t9 = -1176+83 = -1093
    // res = 1284 + 106 + 1 - 1093 = 298
    %r = call @arm32_spill_clobber(7, 13, 19, 29)
    %ok = cmp_eq.i32 %r, 298
    br %ok, .pass, .fail
.fail:
    ret 1
.pass:
    ret 0
}
