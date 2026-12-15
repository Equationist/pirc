.target "xtensa-unknown-elf"

.proc @clz32 (%p_0: i32) : i8, cc "c", zeroext
entry:
    %loc_0 = alloca i32, align 4
    store.i32 %p_0, %loc_0, align 4
    %loc_1 = alloca i8, align 1
    %t0 = const.i8 0
    store.i8 %t0, %loc_1, align 1
    %t1 = load.i32 %loc_0, align 4
    %t2 = const.i32 0
    %t3 = cmp_eq.i32 %t1, %t2
    %t4 = zext.i32 %t3
    %t5 = cmp_ne.i32 %t4, 0
    br %t5, if_t_0, if_end_0
if_t_0:
    %t6 = const.i8 32
    ret %t6
if_end_0:
    jmp for_cond_1
for_cond_1:
    %t7 = load.i32 %loc_0, align 4
    %t8 = const.i32 2147483648
    %t9 = and.i32 %t7, %t8
    %t10 = const.i32 0
    %t11 = cmp_eq.i32 %t9, %t10
    %t12 = zext.i32 %t11
    %t13 = cmp_ne.i32 %t12, 0
    %t14 = cmp_eq.i8 %t13, 0
    br %t14, brk_1, for_body_1
for_body_1:
    %t15 = load.i32 %loc_0, align 4
    %t16 = const.i32 1
    %t17 = shl.i32 %t15, %t16
    store.i32 %t17, %loc_0, align 4
    %t18 = load.i8 %loc_1, align 1
    %t19 = zext.i32 %t18
    %t20 = const.i32 1
    %t21 = add.i32 %t19, %t20
    %t22 = trunc.i8 %t21
    store.i8 %t22, %loc_1, align 1
    %t23 = zext.i32 %t22
    %t24 = const.i32 4294967295
    %t25 = add.i32 %t23, %t24
    %t26 = trunc.i8 %t25
    jmp cont_1
cont_1:
    jmp for_cond_1
brk_1:
    %t27 = load.i8 %loc_1, align 1
    ret %t27
.endproc

.proc @clz64 (%p_0: i64) : i8, cc "c", zeroext
entry:
    %loc_0 = alloca i64, align 8
    store.i64 %p_0, %loc_0, align 8
    %loc_1 = alloca i32, align 4
    %t0 = load.i64 %loc_0, align 8
    %t1 = const.i32 32
    %t2 = zext.i64 %t1
    %t3 = shr.i64 %t0, %t2
    %t4 = trunc.i32 %t3
    store.i32 %t4, %loc_1, align 4
    %t5 = load.i32 %loc_1, align 4
    %t6 = const.i32 0
    %t7 = cmp_ne.i32 %t5, %t6
    %t8 = zext.i32 %t7
    %t9 = cmp_ne.i32 %t8, 0
    br %t9, if_t_0, if_end_0
if_t_0:
    %t10 = load.i32 %loc_1, align 4
    %t11 = call @clz32(%t10)
    ret %t11
if_end_0:
    %t12 = const.i32 32
    %t13 = load.i64 %loc_0, align 8
    %t14 = trunc.i32 %t13
    %t15 = call @clz32(%t14)
    %t16 = zext.i32 %t15
    %t17 = add.i32 %t12, %t16
    %t18 = trunc.i8 %t17
    ret %t18
.endproc

.proc @rshift_sticky32 (%p_0: i32, %p_1: i32) : i32, cc "c"
entry:
    %loc_0 = alloca i32, align 4
    store.i32 %p_0, %loc_0, align 4
    %loc_1 = alloca i32, align 4
    store.i32 %p_1, %loc_1, align 4
    %loc_2 = alloca i32, align 4
    %t0 = load.i32 %loc_1, align 4
    %t1 = const.i32 0
    %t2 = cmp_eq.i32 %t0, %t1
    %t3 = zext.i32 %t2
    %t4 = cmp_ne.i32 %t3, 0
    br %t4, if_t_0, if_end_0
if_t_0:
    %t5 = load.i32 %loc_0, align 4
    ret %t5
if_end_0:
    %t6 = load.i32 %loc_1, align 4
    %t7 = const.i32 32
    %t8 = cmp_ge_u.i32 %t6, %t7
    %t9 = zext.i32 %t8
    %t10 = cmp_ne.i32 %t9, 0
    br %t10, if_t_1, if_end_1
if_t_1:
    %t11 = load.i32 %loc_0, align 4
    %t12 = cmp_ne.i32 %t11, 0
    %t13 = cmp_ne.i8 %t12, 0
    br %t13, cond_t_2, cond_e_3
cond_t_2:
    %t14 = const.i32 1
    jmp cond_end_4(%t14)
cond_e_3:
    %t15 = const.i32 0
    jmp cond_end_4(%t15)
cond_end_4 (%t16: i32):
    ret %t16
if_end_1:
    %t17 = load.i32 %loc_0, align 4
    %t18 = const.i32 1
    %t19 = load.i32 %loc_1, align 4
    %t20 = shl.i32 %t18, %t19
    %t21 = const.i32 1
    %t22 = sub.i32 %t20, %t21
    %t23 = and.i32 %t17, %t22
    store.i32 %t23, %loc_2, align 4
    %t24 = load.i32 %loc_0, align 4
    %t25 = load.i32 %loc_1, align 4
    %t26 = shr.i32 %t24, %t25
    %t27 = load.i32 %loc_2, align 4
    %t28 = cmp_ne.i32 %t27, 0
    %t29 = cmp_ne.i8 %t28, 0
    br %t29, cond_t_5, cond_e_6
cond_t_5:
    %t30 = const.i32 1
    jmp cond_end_7(%t30)
cond_e_6:
    %t31 = const.i32 0
    jmp cond_end_7(%t31)
cond_end_7 (%t32: i32):
    %t33 = or.i32 %t26, %t32
    ret %t33
.endproc

.proc @rshift_sticky64 (%p_0: i64, %p_1: i32) : i64, cc "c"
entry:
    %loc_0 = alloca i64, align 8
    store.i64 %p_0, %loc_0, align 8
    %loc_1 = alloca i32, align 4
    store.i32 %p_1, %loc_1, align 4
    %loc_2 = alloca i64, align 8
    %t0 = load.i32 %loc_1, align 4
    %t1 = const.i32 0
    %t2 = cmp_eq.i32 %t0, %t1
    %t3 = zext.i32 %t2
    %t4 = cmp_ne.i32 %t3, 0
    br %t4, if_t_0, if_end_0
if_t_0:
    %t5 = load.i64 %loc_0, align 8
    ret %t5
if_end_0:
    %t6 = load.i32 %loc_1, align 4
    %t7 = const.i32 64
    %t8 = cmp_ge_u.i32 %t6, %t7
    %t9 = zext.i32 %t8
    %t10 = cmp_ne.i32 %t9, 0
    br %t10, if_t_1, if_end_1
if_t_1:
    %t11 = load.i64 %loc_0, align 8
    %t12 = cmp_ne.i64 %t11, 0
    %t13 = cmp_ne.i8 %t12, 0
    br %t13, cond_t_2, cond_e_3
cond_t_2:
    %t14 = const.i32 1
    jmp cond_end_4(%t14)
cond_e_3:
    %t15 = const.i32 0
    jmp cond_end_4(%t15)
cond_end_4 (%t16: i32):
    %t17 = zext.i64 %t16
    ret %t17
if_end_1:
    %t18 = load.i64 %loc_0, align 8
    %t19 = const.i64 1
    %t20 = load.i32 %loc_1, align 4
    %t21 = zext.i64 %t20
    %t22 = shl.i64 %t19, %t21
    %t23 = const.i64 1
    %t24 = sub.i64 %t22, %t23
    %t25 = and.i64 %t18, %t24
    store.i64 %t25, %loc_2, align 8
    %t26 = load.i64 %loc_0, align 8
    %t27 = load.i32 %loc_1, align 4
    %t28 = zext.i64 %t27
    %t29 = shr.i64 %t26, %t28
    %t30 = load.i64 %loc_2, align 8
    %t31 = cmp_ne.i64 %t30, 0
    %t32 = cmp_ne.i8 %t31, 0
    br %t32, cond_t_5, cond_e_6
cond_t_5:
    %t33 = const.i64 1
    jmp cond_end_7(%t33)
cond_e_6:
    %t34 = const.i64 0
    jmp cond_end_7(%t34)
cond_end_7 (%t35: i64):
    %t36 = or.i64 %t29, %t35
    ret %t36
.endproc

.proc @pack_sf (%p_0: i32, %p_1: i32, %p_2: i32) : i32, cc "c"
entry:
    %loc_0 = alloca i32, align 4
    store.i32 %p_0, %loc_0, align 4
    %loc_1 = alloca i32, align 4
    store.i32 %p_1, %loc_1, align 4
    %loc_2 = alloca i32, align 4
    store.i32 %p_2, %loc_2, align 4
    %loc_3 = alloca i32, align 4
    %loc_4 = alloca i32, align 4
    %loc_5 = alloca i32, align 4
    %t0 = load.i32 %loc_2, align 4
    %t1 = const.i32 0
    %t2 = cmp_eq.i32 %t0, %t1
    %t3 = zext.i32 %t2
    %t4 = cmp_ne.i32 %t3, 0
    br %t4, if_t_0, if_end_0
if_t_0:
    %t5 = load.i32 %loc_0, align 4
    %t6 = const.i32 31
    %t7 = shl.i32 %t5, %t6
    ret %t7
if_end_0:
    jmp for_cond_1
for_cond_1:
    %t8 = load.i32 %loc_2, align 4
    %t9 = const.i32 1
    %t10 = const.i32 27
    %t11 = shl.i32 %t9, %t10
    %t12 = cmp_ge_u.i32 %t8, %t11
    %t13 = zext.i32 %t12
    %t14 = cmp_ne.i32 %t13, 0
    %t15 = cmp_eq.i8 %t14, 0
    br %t15, brk_1, for_body_1
for_body_1:
    %t16 = load.i32 %loc_2, align 4
    %t17 = const.i32 1
    %t18 = and.i32 %t16, %t17
    store.i32 %t18, %loc_5, align 4
    %t19 = load.i32 %loc_2, align 4
    %t20 = const.i32 1
    %t21 = shr.i32 %t19, %t20
    %t22 = load.i32 %loc_5, align 4
    %t23 = or.i32 %t21, %t22
    store.i32 %t23, %loc_2, align 4
    %t24 = load.i32 %loc_1, align 4
    %t25 = const.i32 1
    %t26 = add.i32 %t24, %t25
    store.i32 %t26, %loc_1, align 4
    %t27 = const.i32 4294967295
    %t28 = add.i32 %t26, %t27
    jmp cont_1
cont_1:
    jmp for_cond_1
brk_1:
    jmp for_cond_2
for_cond_2:
    %t29 = load.i32 %loc_2, align 4
    %t30 = const.i32 1
    %t31 = const.i32 26
    %t32 = shl.i32 %t30, %t31
    %t33 = cmp_lt_u.i32 %t29, %t32
    %t34 = zext.i32 %t33
    %t35 = cmp_ne.i32 %t34, 0
    %t36 = cmp_eq.i8 %t35, 0
    br %t36, brk_2, for_body_2
for_body_2:
    %t37 = load.i32 %loc_2, align 4
    %t38 = const.i32 1
    %t39 = shl.i32 %t37, %t38
    store.i32 %t39, %loc_2, align 4
    %t40 = load.i32 %loc_1, align 4
    %t41 = const.i32 4294967295
    %t42 = add.i32 %t40, %t41
    store.i32 %t42, %loc_1, align 4
    %t43 = const.i32 1
    %t44 = add.i32 %t42, %t43
    jmp cont_2
cont_2:
    jmp for_cond_2
brk_2:
    %t45 = load.i32 %loc_1, align 4
    %t46 = const.i32 0
    %t47 = cmp_le_s.i32 %t45, %t46
    %t48 = zext.i32 %t47
    %t49 = cmp_ne.i32 %t48, 0
    br %t49, if_t_3, if_end_3
if_t_3:
    %t50 = load.i32 %loc_2, align 4
    %t51 = const.i32 1
    %t52 = load.i32 %loc_1, align 4
    %t53 = sub.i32 %t51, %t52
    %t54 = call @rshift_sticky32(%t50, %t53)
    store.i32 %t54, %loc_2, align 4
    %t55 = const.i32 0
    store.i32 %t55, %loc_1, align 4
    jmp if_end_3
if_end_3:
    %t56 = load.i32 %loc_2, align 4
    %t57 = const.i32 7
    %t58 = and.i32 %t56, %t57
    store.i32 %t58, %loc_4, align 4
    %t59 = load.i32 %loc_2, align 4
    %t60 = const.i32 3
    %t61 = shr.i32 %t59, %t60
    store.i32 %t61, %loc_3, align 4
    %t62 = load.i32 %loc_4, align 4
    %t63 = const.i32 4
    %t64 = cmp_gt_u.i32 %t62, %t63
    %t65 = zext.i32 %t64
    %t66 = cmp_ne.i32 %t65, 0
    br %t66, lor_end_6(1), lor_r_5
lor_r_5:
    %t67 = load.i32 %loc_4, align 4
    %t68 = const.i32 4
    %t69 = cmp_eq.i32 %t67, %t68
    %t70 = zext.i32 %t69
    %t71 = cmp_ne.i32 %t70, 0
    br %t71, land_r_7, land_end_8(0)
land_r_7:
    %t72 = load.i32 %loc_3, align 4
    %t73 = const.i32 1
    %t74 = and.i32 %t72, %t73
    %t75 = const.i32 0
    %t76 = cmp_ne.i32 %t74, %t75
    %t77 = zext.i32 %t76
    %t78 = cmp_ne.i32 %t77, 0
    jmp land_end_8(%t78)
land_end_8 (%t79: i8):
    %t80 = zext.i32 %t79
    %t81 = cmp_ne.i32 %t80, 0
    jmp lor_end_6(%t81)
lor_end_6 (%t82: i8):
    %t83 = zext.i32 %t82
    %t84 = cmp_ne.i32 %t83, 0
    br %t84, if_t_4, if_end_4
if_t_4:
    %t85 = load.i32 %loc_3, align 4
    %t86 = const.i32 1
    %t87 = add.i32 %t85, %t86
    store.i32 %t87, %loc_3, align 4
    %t88 = const.i32 4294967295
    %t89 = add.i32 %t87, %t88
    %t90 = load.i32 %loc_1, align 4
    %t91 = const.i32 0
    %t92 = cmp_eq.i32 %t90, %t91
    %t93 = zext.i32 %t92
    %t94 = cmp_ne.i32 %t93, 0
    br %t94, land_r_10, land_end_11(0)
land_r_10:
    %t95 = load.i32 %loc_3, align 4
    %t96 = const.i32 1
    %t97 = const.i32 23
    %t98 = shl.i32 %t96, %t97
    %t99 = cmp_eq.i32 %t95, %t98
    %t100 = zext.i32 %t99
    %t101 = cmp_ne.i32 %t100, 0
    jmp land_end_11(%t101)
land_end_11 (%t102: i8):
    %t103 = zext.i32 %t102
    %t104 = cmp_ne.i32 %t103, 0
    br %t104, if_t_9, if_e_9
if_t_9:
    %t105 = const.i32 1
    store.i32 %t105, %loc_1, align 4
    jmp if_end_9
if_e_9:
    %t106 = load.i32 %loc_3, align 4
    %t107 = const.i32 1
    %t108 = const.i32 24
    %t109 = shl.i32 %t107, %t108
    %t110 = cmp_ge_u.i32 %t106, %t109
    %t111 = zext.i32 %t110
    %t112 = cmp_ne.i32 %t111, 0
    br %t112, if_t_12, if_end_12
if_t_12:
    %t113 = load.i32 %loc_3, align 4
    %t114 = const.i32 1
    %t115 = shr.i32 %t113, %t114
    store.i32 %t115, %loc_3, align 4
    %t116 = load.i32 %loc_1, align 4
    %t117 = const.i32 1
    %t118 = add.i32 %t116, %t117
    store.i32 %t118, %loc_1, align 4
    %t119 = const.i32 4294967295
    %t120 = add.i32 %t118, %t119
    jmp if_end_12
if_end_12:
    jmp if_end_9
if_end_9:
    jmp if_end_4
if_end_4:
    %t121 = load.i32 %loc_1, align 4
    %t122 = const.i32 255
    %t123 = cmp_ge_s.i32 %t121, %t122
    %t124 = zext.i32 %t123
    %t125 = cmp_ne.i32 %t124, 0
    br %t125, if_t_13, if_end_13
if_t_13:
    %t126 = load.i32 %loc_0, align 4
    %t127 = const.i32 31
    %t128 = shl.i32 %t126, %t127
    %t129 = const.i32 2139095040
    %t130 = or.i32 %t128, %t129
    ret %t130
if_end_13:
    %t131 = load.i32 %loc_0, align 4
    %t132 = const.i32 31
    %t133 = shl.i32 %t131, %t132
    %t134 = load.i32 %loc_1, align 4
    %t135 = const.i32 23
    %t136 = shl.i32 %t134, %t135
    %t137 = or.i32 %t133, %t136
    %t138 = load.i32 %loc_3, align 4
    %t139 = const.i32 8388607
    %t140 = and.i32 %t138, %t139
    %t141 = or.i32 %t137, %t140
    ret %t141
.endproc

.proc @pack_df (%p_0: i64, %p_1: i32, %p_2: i64) : i64, cc "c"
entry:
    %loc_0 = alloca i64, align 8
    store.i64 %p_0, %loc_0, align 8
    %loc_1 = alloca i32, align 4
    store.i32 %p_1, %loc_1, align 4
    %loc_2 = alloca i64, align 8
    store.i64 %p_2, %loc_2, align 8
    %loc_3 = alloca i64, align 8
    %loc_4 = alloca i64, align 8
    %loc_5 = alloca i64, align 8
    %t0 = load.i64 %loc_2, align 8
    %t1 = const.i64 0
    %t2 = cmp_eq.i64 %t0, %t1
    %t3 = zext.i32 %t2
    %t4 = cmp_ne.i32 %t3, 0
    br %t4, if_t_0, if_end_0
if_t_0:
    %t5 = load.i64 %loc_0, align 8
    %t6 = const.i32 63
    %t7 = zext.i64 %t6
    %t8 = shl.i64 %t5, %t7
    ret %t8
if_end_0:
    jmp for_cond_1
for_cond_1:
    %t9 = load.i64 %loc_2, align 8
    %t10 = const.i64 1
    %t11 = const.i32 56
    %t12 = zext.i64 %t11
    %t13 = shl.i64 %t10, %t12
    %t14 = cmp_ge_u.i64 %t9, %t13
    %t15 = zext.i32 %t14
    %t16 = cmp_ne.i32 %t15, 0
    %t17 = cmp_eq.i8 %t16, 0
    br %t17, brk_1, for_body_1
for_body_1:
    %t18 = load.i64 %loc_2, align 8
    %t19 = const.i64 1
    %t20 = and.i64 %t18, %t19
    store.i64 %t20, %loc_5, align 8
    %t21 = load.i64 %loc_2, align 8
    %t22 = const.i32 1
    %t23 = zext.i64 %t22
    %t24 = shr.i64 %t21, %t23
    %t25 = load.i64 %loc_5, align 8
    %t26 = or.i64 %t24, %t25
    store.i64 %t26, %loc_2, align 8
    %t27 = load.i32 %loc_1, align 4
    %t28 = const.i32 1
    %t29 = add.i32 %t27, %t28
    store.i32 %t29, %loc_1, align 4
    %t30 = const.i32 4294967295
    %t31 = add.i32 %t29, %t30
    jmp cont_1
cont_1:
    jmp for_cond_1
brk_1:
    jmp for_cond_2
for_cond_2:
    %t32 = load.i64 %loc_2, align 8
    %t33 = const.i64 1
    %t34 = const.i32 55
    %t35 = zext.i64 %t34
    %t36 = shl.i64 %t33, %t35
    %t37 = cmp_lt_u.i64 %t32, %t36
    %t38 = zext.i32 %t37
    %t39 = cmp_ne.i32 %t38, 0
    %t40 = cmp_eq.i8 %t39, 0
    br %t40, brk_2, for_body_2
for_body_2:
    %t41 = load.i64 %loc_2, align 8
    %t42 = const.i32 1
    %t43 = zext.i64 %t42
    %t44 = shl.i64 %t41, %t43
    store.i64 %t44, %loc_2, align 8
    %t45 = load.i32 %loc_1, align 4
    %t46 = const.i32 4294967295
    %t47 = add.i32 %t45, %t46
    store.i32 %t47, %loc_1, align 4
    %t48 = const.i32 1
    %t49 = add.i32 %t47, %t48
    jmp cont_2
cont_2:
    jmp for_cond_2
brk_2:
    %t50 = load.i32 %loc_1, align 4
    %t51 = const.i32 0
    %t52 = cmp_le_s.i32 %t50, %t51
    %t53 = zext.i32 %t52
    %t54 = cmp_ne.i32 %t53, 0
    br %t54, if_t_3, if_end_3
if_t_3:
    %t55 = load.i64 %loc_2, align 8
    %t56 = const.i32 1
    %t57 = load.i32 %loc_1, align 4
    %t58 = sub.i32 %t56, %t57
    %t59 = call @rshift_sticky64(%t55, %t58)
    store.i64 %t59, %loc_2, align 8
    %t60 = const.i32 0
    store.i32 %t60, %loc_1, align 4
    jmp if_end_3
if_end_3:
    %t61 = load.i64 %loc_2, align 8
    %t62 = const.i64 7
    %t63 = and.i64 %t61, %t62
    store.i64 %t63, %loc_4, align 8
    %t64 = load.i64 %loc_2, align 8
    %t65 = const.i32 3
    %t66 = zext.i64 %t65
    %t67 = shr.i64 %t64, %t66
    store.i64 %t67, %loc_3, align 8
    %t68 = load.i64 %loc_4, align 8
    %t69 = const.i64 4
    %t70 = cmp_gt_u.i64 %t68, %t69
    %t71 = zext.i32 %t70
    %t72 = cmp_ne.i32 %t71, 0
    br %t72, lor_end_6(1), lor_r_5
lor_r_5:
    %t73 = load.i64 %loc_4, align 8
    %t74 = const.i64 4
    %t75 = cmp_eq.i64 %t73, %t74
    %t76 = zext.i32 %t75
    %t77 = cmp_ne.i32 %t76, 0
    br %t77, land_r_7, land_end_8(0)
land_r_7:
    %t78 = load.i64 %loc_3, align 8
    %t79 = const.i64 1
    %t80 = and.i64 %t78, %t79
    %t81 = const.i64 0
    %t82 = cmp_ne.i64 %t80, %t81
    %t83 = zext.i32 %t82
    %t84 = cmp_ne.i32 %t83, 0
    jmp land_end_8(%t84)
land_end_8 (%t85: i8):
    %t86 = zext.i32 %t85
    %t87 = cmp_ne.i32 %t86, 0
    jmp lor_end_6(%t87)
lor_end_6 (%t88: i8):
    %t89 = zext.i32 %t88
    %t90 = cmp_ne.i32 %t89, 0
    br %t90, if_t_4, if_end_4
if_t_4:
    %t91 = load.i64 %loc_3, align 8
    %t92 = const.i64 1
    %t93 = add.i64 %t91, %t92
    store.i64 %t93, %loc_3, align 8
    %t94 = const.i64 18446744073709551615
    %t95 = add.i64 %t93, %t94
    %t96 = load.i32 %loc_1, align 4
    %t97 = const.i32 0
    %t98 = cmp_eq.i32 %t96, %t97
    %t99 = zext.i32 %t98
    %t100 = cmp_ne.i32 %t99, 0
    br %t100, land_r_10, land_end_11(0)
land_r_10:
    %t101 = load.i64 %loc_3, align 8
    %t102 = const.i64 1
    %t103 = const.i32 52
    %t104 = zext.i64 %t103
    %t105 = shl.i64 %t102, %t104
    %t106 = cmp_eq.i64 %t101, %t105
    %t107 = zext.i32 %t106
    %t108 = cmp_ne.i32 %t107, 0
    jmp land_end_11(%t108)
land_end_11 (%t109: i8):
    %t110 = zext.i32 %t109
    %t111 = cmp_ne.i32 %t110, 0
    br %t111, if_t_9, if_e_9
if_t_9:
    %t112 = const.i32 1
    store.i32 %t112, %loc_1, align 4
    jmp if_end_9
if_e_9:
    %t113 = load.i64 %loc_3, align 8
    %t114 = const.i64 1
    %t115 = const.i32 53
    %t116 = zext.i64 %t115
    %t117 = shl.i64 %t114, %t116
    %t118 = cmp_ge_u.i64 %t113, %t117
    %t119 = zext.i32 %t118
    %t120 = cmp_ne.i32 %t119, 0
    br %t120, if_t_12, if_end_12
if_t_12:
    %t121 = load.i64 %loc_3, align 8
    %t122 = const.i32 1
    %t123 = zext.i64 %t122
    %t124 = shr.i64 %t121, %t123
    store.i64 %t124, %loc_3, align 8
    %t125 = load.i32 %loc_1, align 4
    %t126 = const.i32 1
    %t127 = add.i32 %t125, %t126
    store.i32 %t127, %loc_1, align 4
    %t128 = const.i32 4294967295
    %t129 = add.i32 %t127, %t128
    jmp if_end_12
if_end_12:
    jmp if_end_9
if_end_9:
    jmp if_end_4
if_end_4:
    %t130 = load.i32 %loc_1, align 4
    %t131 = const.i32 2047
    %t132 = cmp_ge_s.i32 %t130, %t131
    %t133 = zext.i32 %t132
    %t134 = cmp_ne.i32 %t133, 0
    br %t134, if_t_13, if_end_13
if_t_13:
    %t135 = load.i64 %loc_0, align 8
    %t136 = const.i32 63
    %t137 = zext.i64 %t136
    %t138 = shl.i64 %t135, %t137
    %t139 = const.i64 9218868437227405312
    %t140 = or.i64 %t138, %t139
    ret %t140
if_end_13:
    %t141 = load.i64 %loc_0, align 8
    %t142 = const.i32 63
    %t143 = zext.i64 %t142
    %t144 = shl.i64 %t141, %t143
    %t145 = load.i32 %loc_1, align 4
    %t146 = sext.i64 %t145
    %t147 = const.i32 52
    %t148 = zext.i64 %t147
    %t149 = shl.i64 %t146, %t148
    %t150 = or.i64 %t144, %t149
    %t151 = load.i64 %loc_3, align 8
    %t152 = const.i64 4503599627370495
    %t153 = and.i64 %t151, %t152
    %t154 = or.i64 %t150, %t153
    ret %t154
.endproc

.proc export @__addsf3 (%p_0: i32, %p_1: i32) : i32, cc "c"
entry:
    %loc_0 = alloca i32, align 4
    store.i32 %p_0, %loc_0, align 4
    %loc_1 = alloca i32, align 4
    store.i32 %p_1, %loc_1, align 4
    %loc_2 = alloca i32, align 4
    %loc_3 = alloca i32, align 4
    %loc_4 = alloca i32, align 4
    %loc_5 = alloca i32, align 4
    %loc_6 = alloca i32, align 4
    %loc_7 = alloca i32, align 4
    %loc_8 = alloca i32, align 4
    %loc_9 = alloca i32, align 4
    %loc_10 = alloca i32, align 4
    %loc_11 = alloca i32, align 4
    %loc_12 = alloca i32, align 4
    %loc_13 = alloca i32, align 4
    %loc_14 = alloca i32, align 4
    %loc_15 = alloca i32, align 4
    %t0 = load.i32 %loc_0, align 4
    %t1 = const.i32 31
    %t2 = shr.i32 %t0, %t1
    store.i32 %t2, %loc_12, align 4
    %t3 = load.i32 %loc_1, align 4
    %t4 = const.i32 31
    %t5 = shr.i32 %t3, %t4
    store.i32 %t5, %loc_11, align 4
    %t6 = load.i32 %loc_0, align 4
    %t7 = const.i32 23
    %t8 = shr.i32 %t6, %t7
    %t9 = const.i32 255
    %t10 = and.i32 %t8, %t9
    store.i32 %t10, %loc_10, align 4
    %t11 = load.i32 %loc_1, align 4
    %t12 = const.i32 23
    %t13 = shr.i32 %t11, %t12
    %t14 = const.i32 255
    %t15 = and.i32 %t13, %t14
    store.i32 %t15, %loc_9, align 4
    %t16 = load.i32 %loc_0, align 4
    %t17 = const.i32 8388607
    %t18 = and.i32 %t16, %t17
    store.i32 %t18, %loc_8, align 4
    %t19 = load.i32 %loc_1, align 4
    %t20 = const.i32 8388607
    %t21 = and.i32 %t19, %t20
    store.i32 %t21, %loc_7, align 4
    %t22 = load.i32 %loc_10, align 4
    %t23 = const.i32 255
    %t24 = cmp_eq.i32 %t22, %t23
    %t25 = zext.i32 %t24
    %t26 = cmp_ne.i32 %t25, 0
    br %t26, if_t_0, if_end_0
if_t_0:
    %t27 = load.i32 %loc_8, align 4
    %t28 = const.i32 0
    %t29 = cmp_ne.i32 %t27, %t28
    %t30 = zext.i32 %t29
    %t31 = cmp_ne.i32 %t30, 0
    br %t31, if_t_1, if_end_1
if_t_1:
    %t32 = const.i32 2143289344
    ret %t32
if_end_1:
    %t33 = load.i32 %loc_9, align 4
    %t34 = const.i32 255
    %t35 = cmp_eq.i32 %t33, %t34
    %t36 = zext.i32 %t35
    %t37 = cmp_ne.i32 %t36, 0
    br %t37, land_r_3, land_end_4(0)
land_r_3:
    %t38 = load.i32 %loc_7, align 4
    %t39 = const.i32 0
    %t40 = cmp_ne.i32 %t38, %t39
    %t41 = zext.i32 %t40
    %t42 = cmp_ne.i32 %t41, 0
    jmp land_end_4(%t42)
land_end_4 (%t43: i8):
    %t44 = zext.i32 %t43
    %t45 = cmp_ne.i32 %t44, 0
    br %t45, if_t_2, if_end_2
if_t_2:
    %t46 = const.i32 2143289344
    ret %t46
if_end_2:
    %t47 = load.i32 %loc_9, align 4
    %t48 = const.i32 255
    %t49 = cmp_eq.i32 %t47, %t48
    %t50 = zext.i32 %t49
    %t51 = cmp_ne.i32 %t50, 0
    br %t51, land_r_6, land_end_7(0)
land_r_6:
    %t52 = load.i32 %loc_12, align 4
    %t53 = load.i32 %loc_11, align 4
    %t54 = cmp_ne.i32 %t52, %t53
    %t55 = zext.i32 %t54
    %t56 = cmp_ne.i32 %t55, 0
    jmp land_end_7(%t56)
land_end_7 (%t57: i8):
    %t58 = zext.i32 %t57
    %t59 = cmp_ne.i32 %t58, 0
    br %t59, if_t_5, if_end_5
if_t_5:
    %t60 = const.i32 2143289344
    ret %t60
if_end_5:
    %t61 = load.i32 %loc_0, align 4
    ret %t61
if_end_0:
    %t62 = load.i32 %loc_9, align 4
    %t63 = const.i32 255
    %t64 = cmp_eq.i32 %t62, %t63
    %t65 = zext.i32 %t64
    %t66 = cmp_ne.i32 %t65, 0
    br %t66, if_t_8, if_end_8
if_t_8:
    %t67 = load.i32 %loc_7, align 4
    %t68 = const.i32 0
    %t69 = cmp_ne.i32 %t67, %t68
    %t70 = zext.i32 %t69
    %t71 = cmp_ne.i32 %t70, 0
    br %t71, cond_t_9, cond_e_10
cond_t_9:
    %t72 = const.i32 2143289344
    jmp cond_end_11(%t72)
cond_e_10:
    %t73 = load.i32 %loc_1, align 4
    jmp cond_end_11(%t73)
cond_end_11 (%t74: i32):
    ret %t74
if_end_8:
    %t75 = load.i32 %loc_10, align 4
    %t76 = cmp_ne.i32 %t75, 0
    %t77 = cmp_ne.i8 %t76, 0
    br %t77, cond_t_12, cond_e_13
cond_t_12:
    %t78 = load.i32 %loc_10, align 4
    jmp cond_end_14(%t78)
cond_e_13:
    %t79 = const.i32 1
    jmp cond_end_14(%t79)
cond_end_14 (%t80: i32):
    store.i32 %t80, %loc_6, align 4
    %t81 = load.i32 %loc_9, align 4
    %t82 = cmp_ne.i32 %t81, 0
    %t83 = cmp_ne.i8 %t82, 0
    br %t83, cond_t_15, cond_e_16
cond_t_15:
    %t84 = load.i32 %loc_9, align 4
    jmp cond_end_17(%t84)
cond_e_16:
    %t85 = const.i32 1
    jmp cond_end_17(%t85)
cond_end_17 (%t86: i32):
    store.i32 %t86, %loc_5, align 4
    %t87 = load.i32 %loc_10, align 4
    %t88 = cmp_ne.i32 %t87, 0
    %t89 = cmp_ne.i8 %t88, 0
    br %t89, cond_t_18, cond_e_19
cond_t_18:
    %t90 = load.i32 %loc_8, align 4
    %t91 = const.i32 8388608
    %t92 = or.i32 %t90, %t91
    jmp cond_end_20(%t92)
cond_e_19:
    %t93 = load.i32 %loc_8, align 4
    jmp cond_end_20(%t93)
cond_end_20 (%t94: i32):
    %t95 = const.i32 3
    %t96 = shl.i32 %t94, %t95
    store.i32 %t96, %loc_4, align 4
    %t97 = load.i32 %loc_9, align 4
    %t98 = cmp_ne.i32 %t97, 0
    %t99 = cmp_ne.i8 %t98, 0
    br %t99, cond_t_21, cond_e_22
cond_t_21:
    %t100 = load.i32 %loc_7, align 4
    %t101 = const.i32 8388608
    %t102 = or.i32 %t100, %t101
    jmp cond_end_23(%t102)
cond_e_22:
    %t103 = load.i32 %loc_7, align 4
    jmp cond_end_23(%t103)
cond_end_23 (%t104: i32):
    %t105 = const.i32 3
    %t106 = shl.i32 %t104, %t105
    store.i32 %t106, %loc_3, align 4
    %t107 = load.i32 %loc_4, align 4
    %t108 = const.i32 0
    %t109 = cmp_eq.i32 %t107, %t108
    %t110 = zext.i32 %t109
    %t111 = cmp_ne.i32 %t110, 0
    br %t111, land_r_25, land_end_26(0)
land_r_25:
    %t112 = load.i32 %loc_3, align 4
    %t113 = const.i32 0
    %t114 = cmp_eq.i32 %t112, %t113
    %t115 = zext.i32 %t114
    %t116 = cmp_ne.i32 %t115, 0
    jmp land_end_26(%t116)
land_end_26 (%t117: i8):
    %t118 = zext.i32 %t117
    %t119 = cmp_ne.i32 %t118, 0
    br %t119, if_t_24, if_end_24
if_t_24:
    %t120 = load.i32 %loc_12, align 4
    %t121 = load.i32 %loc_11, align 4
    %t122 = and.i32 %t120, %t121
    %t123 = const.i32 31
    %t124 = shl.i32 %t122, %t123
    ret %t124
if_end_24:
    %t125 = load.i32 %loc_6, align 4
    %t126 = load.i32 %loc_5, align 4
    %t127 = cmp_lt_s.i32 %t125, %t126
    %t128 = zext.i32 %t127
    %t129 = cmp_ne.i32 %t128, 0
    br %t129, lor_end_29(1), lor_r_28
lor_r_28:
    %t130 = load.i32 %loc_6, align 4
    %t131 = load.i32 %loc_5, align 4
    %t132 = cmp_eq.i32 %t130, %t131
    %t133 = zext.i32 %t132
    %t134 = cmp_ne.i32 %t133, 0
    br %t134, land_r_30, land_end_31(0)
land_r_30:
    %t135 = load.i32 %loc_4, align 4
    %t136 = load.i32 %loc_3, align 4
    %t137 = cmp_lt_u.i32 %t135, %t136
    %t138 = zext.i32 %t137
    %t139 = cmp_ne.i32 %t138, 0
    jmp land_end_31(%t139)
land_end_31 (%t140: i8):
    %t141 = zext.i32 %t140
    %t142 = cmp_ne.i32 %t141, 0
    jmp lor_end_29(%t142)
lor_end_29 (%t143: i8):
    %t144 = zext.i32 %t143
    %t145 = cmp_ne.i32 %t144, 0
    br %t145, if_t_27, if_end_27
if_t_27:
    %t146 = load.i32 %loc_12, align 4
    store.i32 %t146, %loc_15, align 4
    %t147 = load.i32 %loc_11, align 4
    store.i32 %t147, %loc_12, align 4
    %t148 = load.i32 %loc_15, align 4
    store.i32 %t148, %loc_11, align 4
    %t149 = load.i32 %loc_6, align 4
    store.i32 %t149, %loc_14, align 4
    %t150 = load.i32 %loc_5, align 4
    store.i32 %t150, %loc_6, align 4
    %t151 = load.i32 %loc_14, align 4
    store.i32 %t151, %loc_5, align 4
    %t152 = load.i32 %loc_4, align 4
    store.i32 %t152, %loc_13, align 4
    %t153 = load.i32 %loc_3, align 4
    store.i32 %t153, %loc_4, align 4
    %t154 = load.i32 %loc_13, align 4
    store.i32 %t154, %loc_3, align 4
    jmp if_end_27
if_end_27:
    %t155 = load.i32 %loc_3, align 4
    %t156 = load.i32 %loc_6, align 4
    %t157 = load.i32 %loc_5, align 4
    %t158 = sub.i32 %t156, %t157
    %t159 = call @rshift_sticky32(%t155, %t158)
    store.i32 %t159, %loc_3, align 4
    %t160 = load.i32 %loc_12, align 4
    %t161 = load.i32 %loc_11, align 4
    %t162 = cmp_eq.i32 %t160, %t161
    %t163 = zext.i32 %t162
    %t164 = cmp_ne.i32 %t163, 0
    br %t164, if_t_32, if_end_32
if_t_32:
    %t165 = load.i32 %loc_12, align 4
    %t166 = load.i32 %loc_6, align 4
    %t167 = load.i32 %loc_4, align 4
    %t168 = load.i32 %loc_3, align 4
    %t169 = add.i32 %t167, %t168
    %t170 = call @pack_sf(%t165, %t166, %t169)
    ret %t170
if_end_32:
    %t171 = load.i32 %loc_4, align 4
    %t172 = load.i32 %loc_3, align 4
    %t173 = sub.i32 %t171, %t172
    store.i32 %t173, %loc_2, align 4
    %t174 = load.i32 %loc_2, align 4
    %t175 = const.i32 0
    %t176 = cmp_eq.i32 %t174, %t175
    %t177 = zext.i32 %t176
    %t178 = cmp_ne.i32 %t177, 0
    br %t178, if_t_33, if_end_33
if_t_33:
    %t179 = const.i32 0
    ret %t179
if_end_33:
    %t180 = load.i32 %loc_12, align 4
    %t181 = load.i32 %loc_6, align 4
    %t182 = load.i32 %loc_2, align 4
    %t183 = call @pack_sf(%t180, %t181, %t182)
    ret %t183
.endproc

.proc export @__subsf3 (%p_0: i32, %p_1: i32) : i32, cc "c"
entry:
    %loc_0 = alloca i32, align 4
    store.i32 %p_0, %loc_0, align 4
    %loc_1 = alloca i32, align 4
    store.i32 %p_1, %loc_1, align 4
    %t0 = load.i32 %loc_0, align 4
    %t1 = load.i32 %loc_1, align 4
    %t2 = const.i32 2147483648
    %t3 = xor.i32 %t1, %t2
    %t4 = call @__addsf3(%t0, %t3)
    ret %t4
.endproc

.proc export @__mulsf3 (%p_0: i32, %p_1: i32) : i32, cc "c"
entry:
    %loc_0 = alloca i32, align 4
    store.i32 %p_0, %loc_0, align 4
    %loc_1 = alloca i32, align 4
    store.i32 %p_1, %loc_1, align 4
    %loc_2 = alloca i32, align 4
    %loc_3 = alloca i64, align 8
    %loc_4 = alloca i32, align 4
    %loc_5 = alloca i32, align 4
    %loc_6 = alloca i32, align 4
    %loc_7 = alloca i32, align 4
    %loc_8 = alloca i32, align 4
    %loc_9 = alloca i32, align 4
    %loc_10 = alloca i32, align 4
    %loc_11 = alloca i32, align 4
    %loc_12 = alloca i32, align 4
    %t0 = load.i32 %loc_0, align 4
    %t1 = load.i32 %loc_1, align 4
    %t2 = xor.i32 %t0, %t1
    %t3 = const.i32 31
    %t4 = shr.i32 %t2, %t3
    store.i32 %t4, %loc_12, align 4
    %t5 = load.i32 %loc_0, align 4
    %t6 = const.i32 23
    %t7 = shr.i32 %t5, %t6
    %t8 = const.i32 255
    %t9 = and.i32 %t7, %t8
    store.i32 %t9, %loc_11, align 4
    %t10 = load.i32 %loc_1, align 4
    %t11 = const.i32 23
    %t12 = shr.i32 %t10, %t11
    %t13 = const.i32 255
    %t14 = and.i32 %t12, %t13
    store.i32 %t14, %loc_10, align 4
    %t15 = load.i32 %loc_0, align 4
    %t16 = const.i32 8388607
    %t17 = and.i32 %t15, %t16
    store.i32 %t17, %loc_9, align 4
    %t18 = load.i32 %loc_1, align 4
    %t19 = const.i32 8388607
    %t20 = and.i32 %t18, %t19
    store.i32 %t20, %loc_8, align 4
    %t21 = load.i32 %loc_11, align 4
    %t22 = const.i32 255
    %t23 = cmp_eq.i32 %t21, %t22
    %t24 = zext.i32 %t23
    %t25 = cmp_ne.i32 %t24, 0
    br %t25, land_r_3, land_end_4(0)
land_r_3:
    %t26 = load.i32 %loc_9, align 4
    %t27 = const.i32 0
    %t28 = cmp_ne.i32 %t26, %t27
    %t29 = zext.i32 %t28
    %t30 = cmp_ne.i32 %t29, 0
    jmp land_end_4(%t30)
land_end_4 (%t31: i8):
    %t32 = zext.i32 %t31
    %t33 = cmp_ne.i32 %t32, 0
    br %t33, lor_end_2(1), lor_r_1
lor_r_1:
    %t34 = load.i32 %loc_10, align 4
    %t35 = const.i32 255
    %t36 = cmp_eq.i32 %t34, %t35
    %t37 = zext.i32 %t36
    %t38 = cmp_ne.i32 %t37, 0
    br %t38, land_r_5, land_end_6(0)
land_r_5:
    %t39 = load.i32 %loc_8, align 4
    %t40 = const.i32 0
    %t41 = cmp_ne.i32 %t39, %t40
    %t42 = zext.i32 %t41
    %t43 = cmp_ne.i32 %t42, 0
    jmp land_end_6(%t43)
land_end_6 (%t44: i8):
    %t45 = zext.i32 %t44
    %t46 = cmp_ne.i32 %t45, 0
    jmp lor_end_2(%t46)
lor_end_2 (%t47: i8):
    %t48 = zext.i32 %t47
    %t49 = cmp_ne.i32 %t48, 0
    br %t49, if_t_0, if_end_0
if_t_0:
    %t50 = const.i32 2143289344
    ret %t50
if_end_0:
    %t51 = load.i32 %loc_11, align 4
    %t52 = const.i32 255
    %t53 = cmp_eq.i32 %t51, %t52
    %t54 = zext.i32 %t53
    %t55 = cmp_ne.i32 %t54, 0
    br %t55, lor_end_9(1), lor_r_8
lor_r_8:
    %t56 = load.i32 %loc_10, align 4
    %t57 = const.i32 255
    %t58 = cmp_eq.i32 %t56, %t57
    %t59 = zext.i32 %t58
    %t60 = cmp_ne.i32 %t59, 0
    jmp lor_end_9(%t60)
lor_end_9 (%t61: i8):
    %t62 = zext.i32 %t61
    %t63 = cmp_ne.i32 %t62, 0
    br %t63, if_t_7, if_end_7
if_t_7:
    %t64 = load.i32 %loc_11, align 4
    %t65 = const.i32 0
    %t66 = cmp_eq.i32 %t64, %t65
    %t67 = zext.i32 %t66
    %t68 = cmp_ne.i32 %t67, 0
    br %t68, land_r_13, land_end_14(0)
land_r_13:
    %t69 = load.i32 %loc_9, align 4
    %t70 = const.i32 0
    %t71 = cmp_eq.i32 %t69, %t70
    %t72 = zext.i32 %t71
    %t73 = cmp_ne.i32 %t72, 0
    jmp land_end_14(%t73)
land_end_14 (%t74: i8):
    %t75 = zext.i32 %t74
    %t76 = cmp_ne.i32 %t75, 0
    br %t76, lor_end_12(1), lor_r_11
lor_r_11:
    %t77 = load.i32 %loc_10, align 4
    %t78 = const.i32 0
    %t79 = cmp_eq.i32 %t77, %t78
    %t80 = zext.i32 %t79
    %t81 = cmp_ne.i32 %t80, 0
    br %t81, land_r_15, land_end_16(0)
land_r_15:
    %t82 = load.i32 %loc_8, align 4
    %t83 = const.i32 0
    %t84 = cmp_eq.i32 %t82, %t83
    %t85 = zext.i32 %t84
    %t86 = cmp_ne.i32 %t85, 0
    jmp land_end_16(%t86)
land_end_16 (%t87: i8):
    %t88 = zext.i32 %t87
    %t89 = cmp_ne.i32 %t88, 0
    jmp lor_end_12(%t89)
lor_end_12 (%t90: i8):
    %t91 = zext.i32 %t90
    %t92 = cmp_ne.i32 %t91, 0
    br %t92, if_t_10, if_end_10
if_t_10:
    %t93 = const.i32 2143289344
    ret %t93
if_end_10:
    %t94 = load.i32 %loc_12, align 4
    %t95 = const.i32 31
    %t96 = shl.i32 %t94, %t95
    %t97 = const.i32 2139095040
    %t98 = or.i32 %t96, %t97
    ret %t98
if_end_7:
    %t99 = load.i32 %loc_11, align 4
    %t100 = const.i32 0
    %t101 = cmp_eq.i32 %t99, %t100
    %t102 = zext.i32 %t101
    %t103 = cmp_ne.i32 %t102, 0
    br %t103, land_r_20, land_end_21(0)
land_r_20:
    %t104 = load.i32 %loc_9, align 4
    %t105 = const.i32 0
    %t106 = cmp_eq.i32 %t104, %t105
    %t107 = zext.i32 %t106
    %t108 = cmp_ne.i32 %t107, 0
    jmp land_end_21(%t108)
land_end_21 (%t109: i8):
    %t110 = zext.i32 %t109
    %t111 = cmp_ne.i32 %t110, 0
    br %t111, lor_end_19(1), lor_r_18
lor_r_18:
    %t112 = load.i32 %loc_10, align 4
    %t113 = const.i32 0
    %t114 = cmp_eq.i32 %t112, %t113
    %t115 = zext.i32 %t114
    %t116 = cmp_ne.i32 %t115, 0
    br %t116, land_r_22, land_end_23(0)
land_r_22:
    %t117 = load.i32 %loc_8, align 4
    %t118 = const.i32 0
    %t119 = cmp_eq.i32 %t117, %t118
    %t120 = zext.i32 %t119
    %t121 = cmp_ne.i32 %t120, 0
    jmp land_end_23(%t121)
land_end_23 (%t122: i8):
    %t123 = zext.i32 %t122
    %t124 = cmp_ne.i32 %t123, 0
    jmp lor_end_19(%t124)
lor_end_19 (%t125: i8):
    %t126 = zext.i32 %t125
    %t127 = cmp_ne.i32 %t126, 0
    br %t127, if_t_17, if_end_17
if_t_17:
    %t128 = load.i32 %loc_12, align 4
    %t129 = const.i32 31
    %t130 = shl.i32 %t128, %t129
    ret %t130
if_end_17:
    %t131 = load.i32 %loc_11, align 4
    %t132 = cmp_ne.i32 %t131, 0
    %t133 = cmp_ne.i8 %t132, 0
    br %t133, cond_t_24, cond_e_25
cond_t_24:
    %t134 = load.i32 %loc_11, align 4
    jmp cond_end_26(%t134)
cond_e_25:
    %t135 = const.i32 1
    jmp cond_end_26(%t135)
cond_end_26 (%t136: i32):
    store.i32 %t136, %loc_7, align 4
    %t137 = load.i32 %loc_10, align 4
    %t138 = cmp_ne.i32 %t137, 0
    %t139 = cmp_ne.i8 %t138, 0
    br %t139, cond_t_27, cond_e_28
cond_t_27:
    %t140 = load.i32 %loc_10, align 4
    jmp cond_end_29(%t140)
cond_e_28:
    %t141 = const.i32 1
    jmp cond_end_29(%t141)
cond_end_29 (%t142: i32):
    store.i32 %t142, %loc_6, align 4
    %t143 = load.i32 %loc_11, align 4
    %t144 = cmp_ne.i32 %t143, 0
    %t145 = cmp_ne.i8 %t144, 0
    br %t145, cond_t_30, cond_e_31
cond_t_30:
    %t146 = load.i32 %loc_9, align 4
    %t147 = const.i32 8388608
    %t148 = or.i32 %t146, %t147
    jmp cond_end_32(%t148)
cond_e_31:
    %t149 = load.i32 %loc_9, align 4
    jmp cond_end_32(%t149)
cond_end_32 (%t150: i32):
    store.i32 %t150, %loc_5, align 4
    %t151 = load.i32 %loc_10, align 4
    %t152 = cmp_ne.i32 %t151, 0
    %t153 = cmp_ne.i8 %t152, 0
    br %t153, cond_t_33, cond_e_34
cond_t_33:
    %t154 = load.i32 %loc_8, align 4
    %t155 = const.i32 8388608
    %t156 = or.i32 %t154, %t155
    jmp cond_end_35(%t156)
cond_e_34:
    %t157 = load.i32 %loc_8, align 4
    jmp cond_end_35(%t157)
cond_end_35 (%t158: i32):
    store.i32 %t158, %loc_4, align 4
    jmp for_cond_36
for_cond_36:
    %t159 = load.i32 %loc_5, align 4
    %t160 = const.i32 8388608
    %t161 = and.i32 %t159, %t160
    %t162 = const.i32 0
    %t163 = cmp_eq.i32 %t161, %t162
    %t164 = zext.i32 %t163
    %t165 = cmp_ne.i32 %t164, 0
    %t166 = cmp_eq.i8 %t165, 0
    br %t166, brk_36, for_body_36
for_body_36:
    %t167 = load.i32 %loc_5, align 4
    %t168 = const.i32 1
    %t169 = shl.i32 %t167, %t168
    store.i32 %t169, %loc_5, align 4
    %t170 = load.i32 %loc_7, align 4
    %t171 = const.i32 4294967295
    %t172 = add.i32 %t170, %t171
    store.i32 %t172, %loc_7, align 4
    %t173 = const.i32 1
    %t174 = add.i32 %t172, %t173
    jmp cont_36
cont_36:
    jmp for_cond_36
brk_36:
    jmp for_cond_37
for_cond_37:
    %t175 = load.i32 %loc_4, align 4
    %t176 = const.i32 8388608
    %t177 = and.i32 %t175, %t176
    %t178 = const.i32 0
    %t179 = cmp_eq.i32 %t177, %t178
    %t180 = zext.i32 %t179
    %t181 = cmp_ne.i32 %t180, 0
    %t182 = cmp_eq.i8 %t181, 0
    br %t182, brk_37, for_body_37
for_body_37:
    %t183 = load.i32 %loc_4, align 4
    %t184 = const.i32 1
    %t185 = shl.i32 %t183, %t184
    store.i32 %t185, %loc_4, align 4
    %t186 = load.i32 %loc_6, align 4
    %t187 = const.i32 4294967295
    %t188 = add.i32 %t186, %t187
    store.i32 %t188, %loc_6, align 4
    %t189 = const.i32 1
    %t190 = add.i32 %t188, %t189
    jmp cont_37
cont_37:
    jmp for_cond_37
brk_37:
    %t191 = load.i32 %loc_5, align 4
    %t192 = zext.i64 %t191
    %t193 = load.i32 %loc_4, align 4
    %t194 = zext.i64 %t193
    %t195 = mul.i64 %t192, %t194
    store.i64 %t195, %loc_3, align 8
    %t196 = load.i32 %loc_7, align 4
    %t197 = load.i32 %loc_6, align 4
    %t198 = add.i32 %t196, %t197
    %t199 = const.i32 127
    %t200 = sub.i32 %t198, %t199
    store.i32 %t200, %loc_2, align 4
    %t201 = load.i64 %loc_3, align 8
    %t202 = const.i64 1
    %t203 = const.i32 47
    %t204 = zext.i64 %t203
    %t205 = shl.i64 %t202, %t204
    %t206 = and.i64 %t201, %t205
    %t207 = cmp_ne.i64 %t206, 0
    %t208 = cmp_ne.i8 %t207, 0
    br %t208, if_t_38, if_e_38
if_t_38:
    %t209 = load.i64 %loc_3, align 8
    %t210 = const.i32 21
    %t211 = call @rshift_sticky64(%t209, %t210)
    store.i64 %t211, %loc_3, align 8
    %t212 = load.i32 %loc_2, align 4
    %t213 = const.i32 1
    %t214 = add.i32 %t212, %t213
    store.i32 %t214, %loc_2, align 4
    %t215 = const.i32 4294967295
    %t216 = add.i32 %t214, %t215
    jmp if_end_38
if_e_38:
    %t217 = load.i64 %loc_3, align 8
    %t218 = const.i32 20
    %t219 = call @rshift_sticky64(%t217, %t218)
    store.i64 %t219, %loc_3, align 8
    jmp if_end_38
if_end_38:
    %t220 = load.i32 %loc_12, align 4
    %t221 = load.i32 %loc_2, align 4
    %t222 = load.i64 %loc_3, align 8
    %t223 = trunc.i32 %t222
    %t224 = call @pack_sf(%t220, %t221, %t223)
    ret %t224
.endproc

.proc export @__divsf3 (%p_0: i32, %p_1: i32) : i32, cc "c"
entry:
    %loc_0 = alloca i32, align 4
    store.i32 %p_0, %loc_0, align 4
    %loc_1 = alloca i32, align 4
    store.i32 %p_1, %loc_1, align 4
    %loc_2 = alloca i32, align 4
    %loc_3 = alloca i32, align 4
    %loc_4 = alloca i32, align 4
    %loc_5 = alloca i32, align 4
    %loc_6 = alloca i32, align 4
    %loc_7 = alloca i32, align 4
    %loc_8 = alloca i32, align 4
    %loc_9 = alloca i32, align 4
    %loc_10 = alloca i32, align 4
    %loc_11 = alloca i32, align 4
    %loc_12 = alloca i32, align 4
    %loc_13 = alloca i32, align 4
    %loc_14 = alloca i32, align 4
    %t0 = load.i32 %loc_0, align 4
    %t1 = load.i32 %loc_1, align 4
    %t2 = xor.i32 %t0, %t1
    %t3 = const.i32 31
    %t4 = shr.i32 %t2, %t3
    store.i32 %t4, %loc_13, align 4
    %t5 = load.i32 %loc_0, align 4
    %t6 = const.i32 23
    %t7 = shr.i32 %t5, %t6
    %t8 = const.i32 255
    %t9 = and.i32 %t7, %t8
    store.i32 %t9, %loc_12, align 4
    %t10 = load.i32 %loc_1, align 4
    %t11 = const.i32 23
    %t12 = shr.i32 %t10, %t11
    %t13 = const.i32 255
    %t14 = and.i32 %t12, %t13
    store.i32 %t14, %loc_11, align 4
    %t15 = load.i32 %loc_0, align 4
    %t16 = const.i32 8388607
    %t17 = and.i32 %t15, %t16
    store.i32 %t17, %loc_10, align 4
    %t18 = load.i32 %loc_1, align 4
    %t19 = const.i32 8388607
    %t20 = and.i32 %t18, %t19
    store.i32 %t20, %loc_9, align 4
    %t21 = load.i32 %loc_12, align 4
    %t22 = const.i32 255
    %t23 = cmp_eq.i32 %t21, %t22
    %t24 = zext.i32 %t23
    %t25 = cmp_ne.i32 %t24, 0
    br %t25, land_r_3, land_end_4(0)
land_r_3:
    %t26 = load.i32 %loc_10, align 4
    %t27 = const.i32 0
    %t28 = cmp_ne.i32 %t26, %t27
    %t29 = zext.i32 %t28
    %t30 = cmp_ne.i32 %t29, 0
    jmp land_end_4(%t30)
land_end_4 (%t31: i8):
    %t32 = zext.i32 %t31
    %t33 = cmp_ne.i32 %t32, 0
    br %t33, lor_end_2(1), lor_r_1
lor_r_1:
    %t34 = load.i32 %loc_11, align 4
    %t35 = const.i32 255
    %t36 = cmp_eq.i32 %t34, %t35
    %t37 = zext.i32 %t36
    %t38 = cmp_ne.i32 %t37, 0
    br %t38, land_r_5, land_end_6(0)
land_r_5:
    %t39 = load.i32 %loc_9, align 4
    %t40 = const.i32 0
    %t41 = cmp_ne.i32 %t39, %t40
    %t42 = zext.i32 %t41
    %t43 = cmp_ne.i32 %t42, 0
    jmp land_end_6(%t43)
land_end_6 (%t44: i8):
    %t45 = zext.i32 %t44
    %t46 = cmp_ne.i32 %t45, 0
    jmp lor_end_2(%t46)
lor_end_2 (%t47: i8):
    %t48 = zext.i32 %t47
    %t49 = cmp_ne.i32 %t48, 0
    br %t49, if_t_0, if_end_0
if_t_0:
    %t50 = const.i32 2143289344
    ret %t50
if_end_0:
    %t51 = load.i32 %loc_12, align 4
    %t52 = const.i32 255
    %t53 = cmp_eq.i32 %t51, %t52
    %t54 = zext.i32 %t53
    %t55 = cmp_ne.i32 %t54, 0
    br %t55, if_t_7, if_end_7
if_t_7:
    %t56 = load.i32 %loc_11, align 4
    %t57 = const.i32 255
    %t58 = cmp_eq.i32 %t56, %t57
    %t59 = zext.i32 %t58
    %t60 = cmp_ne.i32 %t59, 0
    br %t60, if_t_8, if_end_8
if_t_8:
    %t61 = const.i32 2143289344
    ret %t61
if_end_8:
    %t62 = load.i32 %loc_13, align 4
    %t63 = const.i32 31
    %t64 = shl.i32 %t62, %t63
    %t65 = const.i32 2139095040
    %t66 = or.i32 %t64, %t65
    ret %t66
if_end_7:
    %t67 = load.i32 %loc_11, align 4
    %t68 = const.i32 255
    %t69 = cmp_eq.i32 %t67, %t68
    %t70 = zext.i32 %t69
    %t71 = cmp_ne.i32 %t70, 0
    br %t71, if_t_9, if_end_9
if_t_9:
    %t72 = load.i32 %loc_13, align 4
    %t73 = const.i32 31
    %t74 = shl.i32 %t72, %t73
    ret %t74
if_end_9:
    %t75 = load.i32 %loc_11, align 4
    %t76 = const.i32 0
    %t77 = cmp_eq.i32 %t75, %t76
    %t78 = zext.i32 %t77
    %t79 = cmp_ne.i32 %t78, 0
    br %t79, land_r_11, land_end_12(0)
land_r_11:
    %t80 = load.i32 %loc_9, align 4
    %t81 = const.i32 0
    %t82 = cmp_eq.i32 %t80, %t81
    %t83 = zext.i32 %t82
    %t84 = cmp_ne.i32 %t83, 0
    jmp land_end_12(%t84)
land_end_12 (%t85: i8):
    %t86 = zext.i32 %t85
    %t87 = cmp_ne.i32 %t86, 0
    br %t87, if_t_10, if_end_10
if_t_10:
    %t88 = load.i32 %loc_12, align 4
    %t89 = const.i32 0
    %t90 = cmp_eq.i32 %t88, %t89
    %t91 = zext.i32 %t90
    %t92 = cmp_ne.i32 %t91, 0
    br %t92, land_r_14, land_end_15(0)
land_r_14:
    %t93 = load.i32 %loc_10, align 4
    %t94 = const.i32 0
    %t95 = cmp_eq.i32 %t93, %t94
    %t96 = zext.i32 %t95
    %t97 = cmp_ne.i32 %t96, 0
    jmp land_end_15(%t97)
land_end_15 (%t98: i8):
    %t99 = zext.i32 %t98
    %t100 = cmp_ne.i32 %t99, 0
    br %t100, if_t_13, if_end_13
if_t_13:
    %t101 = const.i32 2143289344
    ret %t101
if_end_13:
    %t102 = load.i32 %loc_13, align 4
    %t103 = const.i32 31
    %t104 = shl.i32 %t102, %t103
    %t105 = const.i32 2139095040
    %t106 = or.i32 %t104, %t105
    ret %t106
if_end_10:
    %t107 = load.i32 %loc_12, align 4
    %t108 = const.i32 0
    %t109 = cmp_eq.i32 %t107, %t108
    %t110 = zext.i32 %t109
    %t111 = cmp_ne.i32 %t110, 0
    br %t111, land_r_17, land_end_18(0)
land_r_17:
    %t112 = load.i32 %loc_10, align 4
    %t113 = const.i32 0
    %t114 = cmp_eq.i32 %t112, %t113
    %t115 = zext.i32 %t114
    %t116 = cmp_ne.i32 %t115, 0
    jmp land_end_18(%t116)
land_end_18 (%t117: i8):
    %t118 = zext.i32 %t117
    %t119 = cmp_ne.i32 %t118, 0
    br %t119, if_t_16, if_end_16
if_t_16:
    %t120 = load.i32 %loc_13, align 4
    %t121 = const.i32 31
    %t122 = shl.i32 %t120, %t121
    ret %t122
if_end_16:
    %t123 = load.i32 %loc_12, align 4
    %t124 = cmp_ne.i32 %t123, 0
    %t125 = cmp_ne.i8 %t124, 0
    br %t125, cond_t_19, cond_e_20
cond_t_19:
    %t126 = load.i32 %loc_12, align 4
    jmp cond_end_21(%t126)
cond_e_20:
    %t127 = const.i32 1
    jmp cond_end_21(%t127)
cond_end_21 (%t128: i32):
    store.i32 %t128, %loc_8, align 4
    %t129 = load.i32 %loc_11, align 4
    %t130 = cmp_ne.i32 %t129, 0
    %t131 = cmp_ne.i8 %t130, 0
    br %t131, cond_t_22, cond_e_23
cond_t_22:
    %t132 = load.i32 %loc_11, align 4
    jmp cond_end_24(%t132)
cond_e_23:
    %t133 = const.i32 1
    jmp cond_end_24(%t133)
cond_end_24 (%t134: i32):
    store.i32 %t134, %loc_7, align 4
    %t135 = load.i32 %loc_12, align 4
    %t136 = cmp_ne.i32 %t135, 0
    %t137 = cmp_ne.i8 %t136, 0
    br %t137, cond_t_25, cond_e_26
cond_t_25:
    %t138 = load.i32 %loc_10, align 4
    %t139 = const.i32 8388608
    %t140 = or.i32 %t138, %t139
    jmp cond_end_27(%t140)
cond_e_26:
    %t141 = load.i32 %loc_10, align 4
    jmp cond_end_27(%t141)
cond_end_27 (%t142: i32):
    store.i32 %t142, %loc_6, align 4
    %t143 = load.i32 %loc_11, align 4
    %t144 = cmp_ne.i32 %t143, 0
    %t145 = cmp_ne.i8 %t144, 0
    br %t145, cond_t_28, cond_e_29
cond_t_28:
    %t146 = load.i32 %loc_9, align 4
    %t147 = const.i32 8388608
    %t148 = or.i32 %t146, %t147
    jmp cond_end_30(%t148)
cond_e_29:
    %t149 = load.i32 %loc_9, align 4
    jmp cond_end_30(%t149)
cond_end_30 (%t150: i32):
    store.i32 %t150, %loc_5, align 4
    jmp for_cond_31
for_cond_31:
    %t151 = load.i32 %loc_6, align 4
    %t152 = const.i32 8388608
    %t153 = and.i32 %t151, %t152
    %t154 = const.i32 0
    %t155 = cmp_eq.i32 %t153, %t154
    %t156 = zext.i32 %t155
    %t157 = cmp_ne.i32 %t156, 0
    %t158 = cmp_eq.i8 %t157, 0
    br %t158, brk_31, for_body_31
for_body_31:
    %t159 = load.i32 %loc_6, align 4
    %t160 = const.i32 1
    %t161 = shl.i32 %t159, %t160
    store.i32 %t161, %loc_6, align 4
    %t162 = load.i32 %loc_8, align 4
    %t163 = const.i32 4294967295
    %t164 = add.i32 %t162, %t163
    store.i32 %t164, %loc_8, align 4
    %t165 = const.i32 1
    %t166 = add.i32 %t164, %t165
    jmp cont_31
cont_31:
    jmp for_cond_31
brk_31:
    jmp for_cond_32
for_cond_32:
    %t167 = load.i32 %loc_5, align 4
    %t168 = const.i32 8388608
    %t169 = and.i32 %t167, %t168
    %t170 = const.i32 0
    %t171 = cmp_eq.i32 %t169, %t170
    %t172 = zext.i32 %t171
    %t173 = cmp_ne.i32 %t172, 0
    %t174 = cmp_eq.i8 %t173, 0
    br %t174, brk_32, for_body_32
for_body_32:
    %t175 = load.i32 %loc_5, align 4
    %t176 = const.i32 1
    %t177 = shl.i32 %t175, %t176
    store.i32 %t177, %loc_5, align 4
    %t178 = load.i32 %loc_7, align 4
    %t179 = const.i32 4294967295
    %t180 = add.i32 %t178, %t179
    store.i32 %t180, %loc_7, align 4
    %t181 = const.i32 1
    %t182 = add.i32 %t180, %t181
    jmp cont_32
cont_32:
    jmp for_cond_32
brk_32:
    %t183 = load.i32 %loc_8, align 4
    %t184 = load.i32 %loc_7, align 4
    %t185 = sub.i32 %t183, %t184
    %t186 = const.i32 127
    %t187 = add.i32 %t185, %t186
    store.i32 %t187, %loc_4, align 4
    %t188 = load.i32 %loc_6, align 4
    %t189 = load.i32 %loc_5, align 4
    %t190 = cmp_lt_u.i32 %t188, %t189
    %t191 = zext.i32 %t190
    %t192 = cmp_ne.i32 %t191, 0
    br %t192, if_t_33, if_end_33
if_t_33:
    %t193 = load.i32 %loc_6, align 4
    %t194 = const.i32 1
    %t195 = shl.i32 %t193, %t194
    store.i32 %t195, %loc_6, align 4
    %t196 = load.i32 %loc_4, align 4
    %t197 = const.i32 4294967295
    %t198 = add.i32 %t196, %t197
    store.i32 %t198, %loc_4, align 4
    %t199 = const.i32 1
    %t200 = add.i32 %t198, %t199
    jmp if_end_33
if_end_33:
    %t201 = const.i32 0
    store.i32 %t201, %loc_3, align 4
    %t202 = load.i32 %loc_6, align 4
    store.i32 %t202, %loc_2, align 4
    %t203 = const.i32 26
    store.i32 %t203, %loc_14, align 4
    jmp for_cond_34
for_cond_34:
    %t204 = load.i32 %loc_14, align 4
    %t205 = const.i32 0
    %t206 = cmp_ge_s.i32 %t204, %t205
    %t207 = zext.i32 %t206
    %t208 = cmp_ne.i32 %t207, 0
    %t209 = cmp_eq.i8 %t208, 0
    br %t209, brk_34, for_body_34
for_body_34:
    %t210 = load.i32 %loc_2, align 4
    %t211 = load.i32 %loc_5, align 4
    %t212 = cmp_ge_u.i32 %t210, %t211
    %t213 = zext.i32 %t212
    %t214 = cmp_ne.i32 %t213, 0
    br %t214, if_t_35, if_end_35
if_t_35:
    %t215 = load.i32 %loc_2, align 4
    %t216 = load.i32 %loc_5, align 4
    %t217 = sub.i32 %t215, %t216
    store.i32 %t217, %loc_2, align 4
    %t218 = load.i32 %loc_3, align 4
    %t219 = const.i32 1
    %t220 = load.i32 %loc_14, align 4
    %t221 = shl.i32 %t219, %t220
    %t222 = or.i32 %t218, %t221
    store.i32 %t222, %loc_3, align 4
    jmp if_end_35
if_end_35:
    %t223 = load.i32 %loc_2, align 4
    %t224 = const.i32 1
    %t225 = shl.i32 %t223, %t224
    store.i32 %t225, %loc_2, align 4
    jmp cont_34
cont_34:
    %t226 = load.i32 %loc_14, align 4
    %t227 = const.i32 1
    %t228 = sub.i32 %t226, %t227
    store.i32 %t228, %loc_14, align 4
    jmp for_cond_34
brk_34:
    %t229 = load.i32 %loc_2, align 4
    %t230 = const.i32 0
    %t231 = cmp_ne.i32 %t229, %t230
    %t232 = zext.i32 %t231
    %t233 = cmp_ne.i32 %t232, 0
    br %t233, if_t_36, if_end_36
if_t_36:
    %t234 = load.i32 %loc_3, align 4
    %t235 = const.i32 1
    %t236 = or.i32 %t234, %t235
    store.i32 %t236, %loc_3, align 4
    jmp if_end_36
if_end_36:
    %t237 = load.i32 %loc_13, align 4
    %t238 = load.i32 %loc_4, align 4
    %t239 = load.i32 %loc_3, align 4
    %t240 = call @pack_sf(%t237, %t238, %t239)
    ret %t240
.endproc

.proc export @__pir_fcmp_sf (%p_0: i32, %p_1: i32) : i8, cc "c", signext
entry:
    %loc_0 = alloca i32, align 4
    store.i32 %p_0, %loc_0, align 4
    %loc_1 = alloca i32, align 4
    store.i32 %p_1, %loc_1, align 4
    %loc_2 = alloca i32, align 4
    %loc_3 = alloca i32, align 4
    %loc_4 = alloca i32, align 4
    %loc_5 = alloca i32, align 4
    %t0 = load.i32 %loc_0, align 4
    %t1 = const.i32 2147483647
    %t2 = and.i32 %t0, %t1
    store.i32 %t2, %loc_5, align 4
    %t3 = load.i32 %loc_1, align 4
    %t4 = const.i32 2147483647
    %t5 = and.i32 %t3, %t4
    store.i32 %t5, %loc_4, align 4
    %t6 = load.i32 %loc_5, align 4
    %t7 = const.i32 2139095040
    %t8 = cmp_gt_u.i32 %t6, %t7
    %t9 = zext.i32 %t8
    %t10 = cmp_ne.i32 %t9, 0
    br %t10, lor_end_2(1), lor_r_1
lor_r_1:
    %t11 = load.i32 %loc_4, align 4
    %t12 = const.i32 2139095040
    %t13 = cmp_gt_u.i32 %t11, %t12
    %t14 = zext.i32 %t13
    %t15 = cmp_ne.i32 %t14, 0
    jmp lor_end_2(%t15)
lor_end_2 (%t16: i8):
    %t17 = zext.i32 %t16
    %t18 = cmp_ne.i32 %t17, 0
    br %t18, if_t_0, if_end_0
if_t_0:
    %t19 = const.i8 2
    ret %t19
if_end_0:
    %t20 = load.i32 %loc_5, align 4
    %t21 = const.i32 0
    %t22 = cmp_eq.i32 %t20, %t21
    %t23 = zext.i32 %t22
    %t24 = cmp_ne.i32 %t23, 0
    br %t24, land_r_4, land_end_5(0)
land_r_4:
    %t25 = load.i32 %loc_4, align 4
    %t26 = const.i32 0
    %t27 = cmp_eq.i32 %t25, %t26
    %t28 = zext.i32 %t27
    %t29 = cmp_ne.i32 %t28, 0
    jmp land_end_5(%t29)
land_end_5 (%t30: i8):
    %t31 = zext.i32 %t30
    %t32 = cmp_ne.i32 %t31, 0
    br %t32, if_t_3, if_end_3
if_t_3:
    %t33 = const.i8 0
    ret %t33
if_end_3:
    %t34 = load.i32 %loc_0, align 4
    %t35 = load.i32 %loc_1, align 4
    %t36 = cmp_eq.i32 %t34, %t35
    %t37 = zext.i32 %t36
    %t38 = cmp_ne.i32 %t37, 0
    br %t38, if_t_6, if_end_6
if_t_6:
    %t39 = const.i8 0
    ret %t39
if_end_6:
    %t40 = load.i32 %loc_0, align 4
    %t41 = const.i32 31
    %t42 = shr.i32 %t40, %t41
    store.i32 %t42, %loc_3, align 4
    %t43 = load.i32 %loc_1, align 4
    %t44 = const.i32 31
    %t45 = shr.i32 %t43, %t44
    store.i32 %t45, %loc_2, align 4
    %t46 = load.i32 %loc_3, align 4
    %t47 = load.i32 %loc_2, align 4
    %t48 = cmp_ne.i32 %t46, %t47
    %t49 = zext.i32 %t48
    %t50 = cmp_ne.i32 %t49, 0
    br %t50, if_t_7, if_end_7
if_t_7:
    %t51 = load.i32 %loc_3, align 4
    %t52 = cmp_ne.i32 %t51, 0
    %t53 = cmp_ne.i8 %t52, 0
    br %t53, cond_t_8, cond_e_9
cond_t_8:
    %t54 = const.i32 1
    %t55 = sub.i32 0, %t54
    jmp cond_end_10(%t55)
cond_e_9:
    %t56 = const.i32 1
    jmp cond_end_10(%t56)
cond_end_10 (%t57: i32):
    %t58 = trunc.i8 %t57
    ret %t58
if_end_7:
    %t59 = load.i32 %loc_3, align 4
    %t60 = cmp_ne.i32 %t59, 0
    %t61 = cmp_ne.i8 %t60, 0
    br %t61, if_t_11, if_end_11
if_t_11:
    %t62 = load.i32 %loc_5, align 4
    %t63 = load.i32 %loc_4, align 4
    %t64 = cmp_gt_u.i32 %t62, %t63
    %t65 = zext.i32 %t64
    %t66 = cmp_ne.i32 %t65, 0
    br %t66, cond_t_12, cond_e_13
cond_t_12:
    %t67 = const.i32 1
    %t68 = sub.i32 0, %t67
    jmp cond_end_14(%t68)
cond_e_13:
    %t69 = const.i32 1
    jmp cond_end_14(%t69)
cond_end_14 (%t70: i32):
    %t71 = trunc.i8 %t70
    ret %t71
if_end_11:
    %t72 = load.i32 %loc_5, align 4
    %t73 = load.i32 %loc_4, align 4
    %t74 = cmp_lt_u.i32 %t72, %t73
    %t75 = zext.i32 %t74
    %t76 = cmp_ne.i32 %t75, 0
    br %t76, cond_t_15, cond_e_16
cond_t_15:
    %t77 = const.i32 1
    %t78 = sub.i32 0, %t77
    jmp cond_end_17(%t78)
cond_e_16:
    %t79 = const.i32 1
    jmp cond_end_17(%t79)
cond_end_17 (%t80: i32):
    %t81 = trunc.i8 %t80
    ret %t81
.endproc

.proc export @__adddf3 (%p_0: i64, %p_1: i64) : i64, cc "c"
entry:
    %loc_0 = alloca i64, align 8
    store.i64 %p_0, %loc_0, align 8
    %loc_1 = alloca i64, align 8
    store.i64 %p_1, %loc_1, align 8
    %loc_2 = alloca i64, align 8
    %loc_3 = alloca i64, align 8
    %loc_4 = alloca i64, align 8
    %loc_5 = alloca i32, align 4
    %loc_6 = alloca i32, align 4
    %loc_7 = alloca i64, align 8
    %loc_8 = alloca i64, align 8
    %loc_9 = alloca i32, align 4
    %loc_10 = alloca i32, align 4
    %loc_11 = alloca i64, align 8
    %loc_12 = alloca i64, align 8
    %loc_13 = alloca i64, align 8
    %loc_14 = alloca i32, align 4
    %loc_15 = alloca i64, align 8
    %t0 = load.i64 %loc_0, align 8
    %t1 = const.i32 63
    %t2 = zext.i64 %t1
    %t3 = shr.i64 %t0, %t2
    store.i64 %t3, %loc_12, align 8
    %t4 = load.i64 %loc_1, align 8
    %t5 = const.i32 63
    %t6 = zext.i64 %t5
    %t7 = shr.i64 %t4, %t6
    store.i64 %t7, %loc_11, align 8
    %t8 = load.i64 %loc_0, align 8
    %t9 = const.i32 52
    %t10 = zext.i64 %t9
    %t11 = shr.i64 %t8, %t10
    %t12 = const.i64 2047
    %t13 = and.i64 %t11, %t12
    %t14 = trunc.i32 %t13
    store.i32 %t14, %loc_10, align 4
    %t15 = load.i64 %loc_1, align 8
    %t16 = const.i32 52
    %t17 = zext.i64 %t16
    %t18 = shr.i64 %t15, %t17
    %t19 = const.i64 2047
    %t20 = and.i64 %t18, %t19
    %t21 = trunc.i32 %t20
    store.i32 %t21, %loc_9, align 4
    %t22 = load.i64 %loc_0, align 8
    %t23 = const.i64 4503599627370495
    %t24 = and.i64 %t22, %t23
    store.i64 %t24, %loc_8, align 8
    %t25 = load.i64 %loc_1, align 8
    %t26 = const.i64 4503599627370495
    %t27 = and.i64 %t25, %t26
    store.i64 %t27, %loc_7, align 8
    %t28 = load.i32 %loc_10, align 4
    %t29 = const.i32 2047
    %t30 = cmp_eq.i32 %t28, %t29
    %t31 = zext.i32 %t30
    %t32 = cmp_ne.i32 %t31, 0
    br %t32, if_t_0, if_end_0
if_t_0:
    %t33 = load.i64 %loc_8, align 8
    %t34 = const.i64 0
    %t35 = cmp_ne.i64 %t33, %t34
    %t36 = zext.i32 %t35
    %t37 = cmp_ne.i32 %t36, 0
    br %t37, if_t_1, if_end_1
if_t_1:
    %t38 = const.i64 9221120237041090560
    ret %t38
if_end_1:
    %t39 = load.i32 %loc_9, align 4
    %t40 = const.i32 2047
    %t41 = cmp_eq.i32 %t39, %t40
    %t42 = zext.i32 %t41
    %t43 = cmp_ne.i32 %t42, 0
    br %t43, land_r_3, land_end_4(0)
land_r_3:
    %t44 = load.i64 %loc_7, align 8
    %t45 = const.i64 0
    %t46 = cmp_ne.i64 %t44, %t45
    %t47 = zext.i32 %t46
    %t48 = cmp_ne.i32 %t47, 0
    jmp land_end_4(%t48)
land_end_4 (%t49: i8):
    %t50 = zext.i32 %t49
    %t51 = cmp_ne.i32 %t50, 0
    br %t51, if_t_2, if_end_2
if_t_2:
    %t52 = const.i64 9221120237041090560
    ret %t52
if_end_2:
    %t53 = load.i32 %loc_9, align 4
    %t54 = const.i32 2047
    %t55 = cmp_eq.i32 %t53, %t54
    %t56 = zext.i32 %t55
    %t57 = cmp_ne.i32 %t56, 0
    br %t57, land_r_6, land_end_7(0)
land_r_6:
    %t58 = load.i64 %loc_12, align 8
    %t59 = load.i64 %loc_11, align 8
    %t60 = cmp_ne.i64 %t58, %t59
    %t61 = zext.i32 %t60
    %t62 = cmp_ne.i32 %t61, 0
    jmp land_end_7(%t62)
land_end_7 (%t63: i8):
    %t64 = zext.i32 %t63
    %t65 = cmp_ne.i32 %t64, 0
    br %t65, if_t_5, if_end_5
if_t_5:
    %t66 = const.i64 9221120237041090560
    ret %t66
if_end_5:
    %t67 = load.i64 %loc_0, align 8
    ret %t67
if_end_0:
    %t68 = load.i32 %loc_9, align 4
    %t69 = const.i32 2047
    %t70 = cmp_eq.i32 %t68, %t69
    %t71 = zext.i32 %t70
    %t72 = cmp_ne.i32 %t71, 0
    br %t72, if_t_8, if_end_8
if_t_8:
    %t73 = load.i64 %loc_7, align 8
    %t74 = const.i64 0
    %t75 = cmp_ne.i64 %t73, %t74
    %t76 = zext.i32 %t75
    %t77 = cmp_ne.i32 %t76, 0
    br %t77, cond_t_9, cond_e_10
cond_t_9:
    %t78 = const.i64 9221120237041090560
    jmp cond_end_11(%t78)
cond_e_10:
    %t79 = load.i64 %loc_1, align 8
    jmp cond_end_11(%t79)
cond_end_11 (%t80: i64):
    ret %t80
if_end_8:
    %t81 = load.i32 %loc_10, align 4
    %t82 = cmp_ne.i32 %t81, 0
    %t83 = cmp_ne.i8 %t82, 0
    br %t83, cond_t_12, cond_e_13
cond_t_12:
    %t84 = load.i32 %loc_10, align 4
    jmp cond_end_14(%t84)
cond_e_13:
    %t85 = const.i32 1
    jmp cond_end_14(%t85)
cond_end_14 (%t86: i32):
    store.i32 %t86, %loc_6, align 4
    %t87 = load.i32 %loc_9, align 4
    %t88 = cmp_ne.i32 %t87, 0
    %t89 = cmp_ne.i8 %t88, 0
    br %t89, cond_t_15, cond_e_16
cond_t_15:
    %t90 = load.i32 %loc_9, align 4
    jmp cond_end_17(%t90)
cond_e_16:
    %t91 = const.i32 1
    jmp cond_end_17(%t91)
cond_end_17 (%t92: i32):
    store.i32 %t92, %loc_5, align 4
    %t93 = load.i32 %loc_10, align 4
    %t94 = cmp_ne.i32 %t93, 0
    %t95 = cmp_ne.i8 %t94, 0
    br %t95, cond_t_18, cond_e_19
cond_t_18:
    %t96 = load.i64 %loc_8, align 8
    %t97 = const.i64 1
    %t98 = const.i32 52
    %t99 = zext.i64 %t98
    %t100 = shl.i64 %t97, %t99
    %t101 = or.i64 %t96, %t100
    jmp cond_end_20(%t101)
cond_e_19:
    %t102 = load.i64 %loc_8, align 8
    jmp cond_end_20(%t102)
cond_end_20 (%t103: i64):
    %t104 = const.i32 3
    %t105 = zext.i64 %t104
    %t106 = shl.i64 %t103, %t105
    store.i64 %t106, %loc_4, align 8
    %t107 = load.i32 %loc_9, align 4
    %t108 = cmp_ne.i32 %t107, 0
    %t109 = cmp_ne.i8 %t108, 0
    br %t109, cond_t_21, cond_e_22
cond_t_21:
    %t110 = load.i64 %loc_7, align 8
    %t111 = const.i64 1
    %t112 = const.i32 52
    %t113 = zext.i64 %t112
    %t114 = shl.i64 %t111, %t113
    %t115 = or.i64 %t110, %t114
    jmp cond_end_23(%t115)
cond_e_22:
    %t116 = load.i64 %loc_7, align 8
    jmp cond_end_23(%t116)
cond_end_23 (%t117: i64):
    %t118 = const.i32 3
    %t119 = zext.i64 %t118
    %t120 = shl.i64 %t117, %t119
    store.i64 %t120, %loc_3, align 8
    %t121 = load.i64 %loc_4, align 8
    %t122 = const.i64 0
    %t123 = cmp_eq.i64 %t121, %t122
    %t124 = zext.i32 %t123
    %t125 = cmp_ne.i32 %t124, 0
    br %t125, land_r_25, land_end_26(0)
land_r_25:
    %t126 = load.i64 %loc_3, align 8
    %t127 = const.i64 0
    %t128 = cmp_eq.i64 %t126, %t127
    %t129 = zext.i32 %t128
    %t130 = cmp_ne.i32 %t129, 0
    jmp land_end_26(%t130)
land_end_26 (%t131: i8):
    %t132 = zext.i32 %t131
    %t133 = cmp_ne.i32 %t132, 0
    br %t133, if_t_24, if_end_24
if_t_24:
    %t134 = load.i64 %loc_12, align 8
    %t135 = load.i64 %loc_11, align 8
    %t136 = and.i64 %t134, %t135
    %t137 = const.i32 63
    %t138 = zext.i64 %t137
    %t139 = shl.i64 %t136, %t138
    ret %t139
if_end_24:
    %t140 = load.i32 %loc_6, align 4
    %t141 = load.i32 %loc_5, align 4
    %t142 = cmp_lt_s.i32 %t140, %t141
    %t143 = zext.i32 %t142
    %t144 = cmp_ne.i32 %t143, 0
    br %t144, lor_end_29(1), lor_r_28
lor_r_28:
    %t145 = load.i32 %loc_6, align 4
    %t146 = load.i32 %loc_5, align 4
    %t147 = cmp_eq.i32 %t145, %t146
    %t148 = zext.i32 %t147
    %t149 = cmp_ne.i32 %t148, 0
    br %t149, land_r_30, land_end_31(0)
land_r_30:
    %t150 = load.i64 %loc_4, align 8
    %t151 = load.i64 %loc_3, align 8
    %t152 = cmp_lt_u.i64 %t150, %t151
    %t153 = zext.i32 %t152
    %t154 = cmp_ne.i32 %t153, 0
    jmp land_end_31(%t154)
land_end_31 (%t155: i8):
    %t156 = zext.i32 %t155
    %t157 = cmp_ne.i32 %t156, 0
    jmp lor_end_29(%t157)
lor_end_29 (%t158: i8):
    %t159 = zext.i32 %t158
    %t160 = cmp_ne.i32 %t159, 0
    br %t160, if_t_27, if_end_27
if_t_27:
    %t161 = load.i64 %loc_12, align 8
    store.i64 %t161, %loc_15, align 8
    %t162 = load.i64 %loc_11, align 8
    store.i64 %t162, %loc_12, align 8
    %t163 = load.i64 %loc_15, align 8
    store.i64 %t163, %loc_11, align 8
    %t164 = load.i32 %loc_6, align 4
    store.i32 %t164, %loc_14, align 4
    %t165 = load.i32 %loc_5, align 4
    store.i32 %t165, %loc_6, align 4
    %t166 = load.i32 %loc_14, align 4
    store.i32 %t166, %loc_5, align 4
    %t167 = load.i64 %loc_4, align 8
    store.i64 %t167, %loc_13, align 8
    %t168 = load.i64 %loc_3, align 8
    store.i64 %t168, %loc_4, align 8
    %t169 = load.i64 %loc_13, align 8
    store.i64 %t169, %loc_3, align 8
    jmp if_end_27
if_end_27:
    %t170 = load.i64 %loc_3, align 8
    %t171 = load.i32 %loc_6, align 4
    %t172 = load.i32 %loc_5, align 4
    %t173 = sub.i32 %t171, %t172
    %t174 = call @rshift_sticky64(%t170, %t173)
    store.i64 %t174, %loc_3, align 8
    %t175 = load.i64 %loc_12, align 8
    %t176 = load.i64 %loc_11, align 8
    %t177 = cmp_eq.i64 %t175, %t176
    %t178 = zext.i32 %t177
    %t179 = cmp_ne.i32 %t178, 0
    br %t179, if_t_32, if_end_32
if_t_32:
    %t180 = load.i64 %loc_12, align 8
    %t181 = load.i32 %loc_6, align 4
    %t182 = load.i64 %loc_4, align 8
    %t183 = load.i64 %loc_3, align 8
    %t184 = add.i64 %t182, %t183
    %t185 = call @pack_df(%t180, %t181, %t184)
    ret %t185
if_end_32:
    %t186 = load.i64 %loc_4, align 8
    %t187 = load.i64 %loc_3, align 8
    %t188 = sub.i64 %t186, %t187
    store.i64 %t188, %loc_2, align 8
    %t189 = load.i64 %loc_2, align 8
    %t190 = const.i64 0
    %t191 = cmp_eq.i64 %t189, %t190
    %t192 = zext.i32 %t191
    %t193 = cmp_ne.i32 %t192, 0
    br %t193, if_t_33, if_end_33
if_t_33:
    %t194 = const.i64 0
    ret %t194
if_end_33:
    %t195 = load.i64 %loc_12, align 8
    %t196 = load.i32 %loc_6, align 4
    %t197 = load.i64 %loc_2, align 8
    %t198 = call @pack_df(%t195, %t196, %t197)
    ret %t198
.endproc

.proc export @__subdf3 (%p_0: i64, %p_1: i64) : i64, cc "c"
entry:
    %loc_0 = alloca i64, align 8
    store.i64 %p_0, %loc_0, align 8
    %loc_1 = alloca i64, align 8
    store.i64 %p_1, %loc_1, align 8
    %t0 = load.i64 %loc_0, align 8
    %t1 = load.i64 %loc_1, align 8
    %t2 = const.i64 1
    %t3 = const.i32 63
    %t4 = zext.i64 %t3
    %t5 = shl.i64 %t2, %t4
    %t6 = xor.i64 %t1, %t5
    %t7 = call @__adddf3(%t0, %t6)
    ret %t7
.endproc

.proc @u64_mul_wide (%p_0: i64, %p_1: i64, %p_2: ptr, %p_3: ptr) : void, cc "c"
entry:
    %loc_0 = alloca i64, align 8
    store.i64 %p_0, %loc_0, align 8
    %loc_1 = alloca i64, align 8
    store.i64 %p_1, %loc_1, align 8
    %loc_2 = alloca ptr, align 8
    store.ptr %p_2, %loc_2, align 8
    %loc_3 = alloca ptr, align 8
    store.ptr %p_3, %loc_3, align 8
    %loc_4 = alloca i64, align 8
    %loc_5 = alloca i64, align 8
    %loc_6 = alloca i64, align 8
    %loc_7 = alloca i64, align 8
    %loc_8 = alloca i64, align 8
    %loc_9 = alloca i64, align 8
    %loc_10 = alloca i64, align 8
    %loc_11 = alloca i64, align 8
    %loc_12 = alloca i64, align 8
    %t0 = load.i64 %loc_0, align 8
    %t1 = const.i64 4294967295
    %t2 = and.i64 %t0, %t1
    store.i64 %t2, %loc_12, align 8
    %t3 = load.i64 %loc_0, align 8
    %t4 = const.i32 32
    %t5 = zext.i64 %t4
    %t6 = shr.i64 %t3, %t5
    store.i64 %t6, %loc_11, align 8
    %t7 = load.i64 %loc_1, align 8
    %t8 = const.i64 4294967295
    %t9 = and.i64 %t7, %t8
    store.i64 %t9, %loc_10, align 8
    %t10 = load.i64 %loc_1, align 8
    %t11 = const.i32 32
    %t12 = zext.i64 %t11
    %t13 = shr.i64 %t10, %t12
    store.i64 %t13, %loc_9, align 8
    %t14 = load.i64 %loc_12, align 8
    %t15 = load.i64 %loc_10, align 8
    %t16 = mul.i64 %t14, %t15
    store.i64 %t16, %loc_8, align 8
    %t17 = load.i64 %loc_12, align 8
    %t18 = load.i64 %loc_9, align 8
    %t19 = mul.i64 %t17, %t18
    store.i64 %t19, %loc_7, align 8
    %t20 = load.i64 %loc_11, align 8
    %t21 = load.i64 %loc_10, align 8
    %t22 = mul.i64 %t20, %t21
    store.i64 %t22, %loc_6, align 8
    %t23 = load.i64 %loc_11, align 8
    %t24 = load.i64 %loc_9, align 8
    %t25 = mul.i64 %t23, %t24
    store.i64 %t25, %loc_5, align 8
    %t26 = load.i64 %loc_8, align 8
    %t27 = const.i32 32
    %t28 = zext.i64 %t27
    %t29 = shr.i64 %t26, %t28
    %t30 = load.i64 %loc_7, align 8
    %t31 = const.i64 4294967295
    %t32 = and.i64 %t30, %t31
    %t33 = add.i64 %t29, %t32
    %t34 = load.i64 %loc_6, align 8
    %t35 = const.i64 4294967295
    %t36 = and.i64 %t34, %t35
    %t37 = add.i64 %t33, %t36
    store.i64 %t37, %loc_4, align 8
    %t38 = load.ptr %loc_2, align 8
    %t39 = load.i64 %loc_8, align 8
    %t40 = const.i64 4294967295
    %t41 = and.i64 %t39, %t40
    %t42 = load.i64 %loc_4, align 8
    %t43 = const.i32 32
    %t44 = zext.i64 %t43
    %t45 = shl.i64 %t42, %t44
    %t46 = or.i64 %t41, %t45
    store.i64 %t46, %t38, align 8
    %t47 = load.ptr %loc_3, align 8
    %t48 = load.i64 %loc_5, align 8
    %t49 = load.i64 %loc_7, align 8
    %t50 = const.i32 32
    %t51 = zext.i64 %t50
    %t52 = shr.i64 %t49, %t51
    %t53 = add.i64 %t48, %t52
    %t54 = load.i64 %loc_6, align 8
    %t55 = const.i32 32
    %t56 = zext.i64 %t55
    %t57 = shr.i64 %t54, %t56
    %t58 = add.i64 %t53, %t57
    %t59 = load.i64 %loc_4, align 8
    %t60 = const.i32 32
    %t61 = zext.i64 %t60
    %t62 = shr.i64 %t59, %t61
    %t63 = add.i64 %t58, %t62
    store.i64 %t63, %t47, align 8
    ret
.endproc

.proc export @__muldf3 (%p_0: i64, %p_1: i64) : i64, cc "c"
entry:
    %loc_0 = alloca i64, align 8
    store.i64 %p_0, %loc_0, align 8
    %loc_1 = alloca i64, align 8
    store.i64 %p_1, %loc_1, align 8
    %loc_2 = alloca i64, align 8
    %loc_3 = alloca i32, align 4
    %loc_4 = alloca i64, align 8
    %loc_5 = alloca i64, align 8
    %loc_6 = alloca i64, align 8
    %loc_7 = alloca i64, align 8
    %loc_8 = alloca i32, align 4
    %loc_9 = alloca i32, align 4
    %loc_10 = alloca i64, align 8
    %loc_11 = alloca i64, align 8
    %loc_12 = alloca i32, align 4
    %loc_13 = alloca i32, align 4
    %loc_14 = alloca i64, align 8
    %t0 = load.i64 %loc_0, align 8
    %t1 = load.i64 %loc_1, align 8
    %t2 = xor.i64 %t0, %t1
    %t3 = const.i32 63
    %t4 = zext.i64 %t3
    %t5 = shr.i64 %t2, %t4
    store.i64 %t5, %loc_14, align 8
    %t6 = load.i64 %loc_0, align 8
    %t7 = const.i32 52
    %t8 = zext.i64 %t7
    %t9 = shr.i64 %t6, %t8
    %t10 = const.i64 2047
    %t11 = and.i64 %t9, %t10
    %t12 = trunc.i32 %t11
    store.i32 %t12, %loc_13, align 4
    %t13 = load.i64 %loc_1, align 8
    %t14 = const.i32 52
    %t15 = zext.i64 %t14
    %t16 = shr.i64 %t13, %t15
    %t17 = const.i64 2047
    %t18 = and.i64 %t16, %t17
    %t19 = trunc.i32 %t18
    store.i32 %t19, %loc_12, align 4
    %t20 = load.i64 %loc_0, align 8
    %t21 = const.i64 4503599627370495
    %t22 = and.i64 %t20, %t21
    store.i64 %t22, %loc_11, align 8
    %t23 = load.i64 %loc_1, align 8
    %t24 = const.i64 4503599627370495
    %t25 = and.i64 %t23, %t24
    store.i64 %t25, %loc_10, align 8
    %t26 = load.i32 %loc_13, align 4
    %t27 = const.i32 2047
    %t28 = cmp_eq.i32 %t26, %t27
    %t29 = zext.i32 %t28
    %t30 = cmp_ne.i32 %t29, 0
    br %t30, land_r_3, land_end_4(0)
land_r_3:
    %t31 = load.i64 %loc_11, align 8
    %t32 = const.i64 0
    %t33 = cmp_ne.i64 %t31, %t32
    %t34 = zext.i32 %t33
    %t35 = cmp_ne.i32 %t34, 0
    jmp land_end_4(%t35)
land_end_4 (%t36: i8):
    %t37 = zext.i32 %t36
    %t38 = cmp_ne.i32 %t37, 0
    br %t38, lor_end_2(1), lor_r_1
lor_r_1:
    %t39 = load.i32 %loc_12, align 4
    %t40 = const.i32 2047
    %t41 = cmp_eq.i32 %t39, %t40
    %t42 = zext.i32 %t41
    %t43 = cmp_ne.i32 %t42, 0
    br %t43, land_r_5, land_end_6(0)
land_r_5:
    %t44 = load.i64 %loc_10, align 8
    %t45 = const.i64 0
    %t46 = cmp_ne.i64 %t44, %t45
    %t47 = zext.i32 %t46
    %t48 = cmp_ne.i32 %t47, 0
    jmp land_end_6(%t48)
land_end_6 (%t49: i8):
    %t50 = zext.i32 %t49
    %t51 = cmp_ne.i32 %t50, 0
    jmp lor_end_2(%t51)
lor_end_2 (%t52: i8):
    %t53 = zext.i32 %t52
    %t54 = cmp_ne.i32 %t53, 0
    br %t54, if_t_0, if_end_0
if_t_0:
    %t55 = const.i64 9221120237041090560
    ret %t55
if_end_0:
    %t56 = load.i32 %loc_13, align 4
    %t57 = const.i32 2047
    %t58 = cmp_eq.i32 %t56, %t57
    %t59 = zext.i32 %t58
    %t60 = cmp_ne.i32 %t59, 0
    br %t60, lor_end_9(1), lor_r_8
lor_r_8:
    %t61 = load.i32 %loc_12, align 4
    %t62 = const.i32 2047
    %t63 = cmp_eq.i32 %t61, %t62
    %t64 = zext.i32 %t63
    %t65 = cmp_ne.i32 %t64, 0
    jmp lor_end_9(%t65)
lor_end_9 (%t66: i8):
    %t67 = zext.i32 %t66
    %t68 = cmp_ne.i32 %t67, 0
    br %t68, if_t_7, if_end_7
if_t_7:
    %t69 = load.i32 %loc_13, align 4
    %t70 = const.i32 0
    %t71 = cmp_eq.i32 %t69, %t70
    %t72 = zext.i32 %t71
    %t73 = cmp_ne.i32 %t72, 0
    br %t73, land_r_13, land_end_14(0)
land_r_13:
    %t74 = load.i64 %loc_11, align 8
    %t75 = const.i64 0
    %t76 = cmp_eq.i64 %t74, %t75
    %t77 = zext.i32 %t76
    %t78 = cmp_ne.i32 %t77, 0
    jmp land_end_14(%t78)
land_end_14 (%t79: i8):
    %t80 = zext.i32 %t79
    %t81 = cmp_ne.i32 %t80, 0
    br %t81, lor_end_12(1), lor_r_11
lor_r_11:
    %t82 = load.i32 %loc_12, align 4
    %t83 = const.i32 0
    %t84 = cmp_eq.i32 %t82, %t83
    %t85 = zext.i32 %t84
    %t86 = cmp_ne.i32 %t85, 0
    br %t86, land_r_15, land_end_16(0)
land_r_15:
    %t87 = load.i64 %loc_10, align 8
    %t88 = const.i64 0
    %t89 = cmp_eq.i64 %t87, %t88
    %t90 = zext.i32 %t89
    %t91 = cmp_ne.i32 %t90, 0
    jmp land_end_16(%t91)
land_end_16 (%t92: i8):
    %t93 = zext.i32 %t92
    %t94 = cmp_ne.i32 %t93, 0
    jmp lor_end_12(%t94)
lor_end_12 (%t95: i8):
    %t96 = zext.i32 %t95
    %t97 = cmp_ne.i32 %t96, 0
    br %t97, if_t_10, if_end_10
if_t_10:
    %t98 = const.i64 9221120237041090560
    ret %t98
if_end_10:
    %t99 = load.i64 %loc_14, align 8
    %t100 = const.i32 63
    %t101 = zext.i64 %t100
    %t102 = shl.i64 %t99, %t101
    %t103 = const.i64 9218868437227405312
    %t104 = or.i64 %t102, %t103
    ret %t104
if_end_7:
    %t105 = load.i32 %loc_13, align 4
    %t106 = const.i32 0
    %t107 = cmp_eq.i32 %t105, %t106
    %t108 = zext.i32 %t107
    %t109 = cmp_ne.i32 %t108, 0
    br %t109, land_r_20, land_end_21(0)
land_r_20:
    %t110 = load.i64 %loc_11, align 8
    %t111 = const.i64 0
    %t112 = cmp_eq.i64 %t110, %t111
    %t113 = zext.i32 %t112
    %t114 = cmp_ne.i32 %t113, 0
    jmp land_end_21(%t114)
land_end_21 (%t115: i8):
    %t116 = zext.i32 %t115
    %t117 = cmp_ne.i32 %t116, 0
    br %t117, lor_end_19(1), lor_r_18
lor_r_18:
    %t118 = load.i32 %loc_12, align 4
    %t119 = const.i32 0
    %t120 = cmp_eq.i32 %t118, %t119
    %t121 = zext.i32 %t120
    %t122 = cmp_ne.i32 %t121, 0
    br %t122, land_r_22, land_end_23(0)
land_r_22:
    %t123 = load.i64 %loc_10, align 8
    %t124 = const.i64 0
    %t125 = cmp_eq.i64 %t123, %t124
    %t126 = zext.i32 %t125
    %t127 = cmp_ne.i32 %t126, 0
    jmp land_end_23(%t127)
land_end_23 (%t128: i8):
    %t129 = zext.i32 %t128
    %t130 = cmp_ne.i32 %t129, 0
    jmp lor_end_19(%t130)
lor_end_19 (%t131: i8):
    %t132 = zext.i32 %t131
    %t133 = cmp_ne.i32 %t132, 0
    br %t133, if_t_17, if_end_17
if_t_17:
    %t134 = load.i64 %loc_14, align 8
    %t135 = const.i32 63
    %t136 = zext.i64 %t135
    %t137 = shl.i64 %t134, %t136
    ret %t137
if_end_17:
    %t138 = load.i32 %loc_13, align 4
    %t139 = cmp_ne.i32 %t138, 0
    %t140 = cmp_ne.i8 %t139, 0
    br %t140, cond_t_24, cond_e_25
cond_t_24:
    %t141 = load.i32 %loc_13, align 4
    jmp cond_end_26(%t141)
cond_e_25:
    %t142 = const.i32 1
    jmp cond_end_26(%t142)
cond_end_26 (%t143: i32):
    store.i32 %t143, %loc_9, align 4
    %t144 = load.i32 %loc_12, align 4
    %t145 = cmp_ne.i32 %t144, 0
    %t146 = cmp_ne.i8 %t145, 0
    br %t146, cond_t_27, cond_e_28
cond_t_27:
    %t147 = load.i32 %loc_12, align 4
    jmp cond_end_29(%t147)
cond_e_28:
    %t148 = const.i32 1
    jmp cond_end_29(%t148)
cond_end_29 (%t149: i32):
    store.i32 %t149, %loc_8, align 4
    %t150 = load.i32 %loc_13, align 4
    %t151 = cmp_ne.i32 %t150, 0
    %t152 = cmp_ne.i8 %t151, 0
    br %t152, cond_t_30, cond_e_31
cond_t_30:
    %t153 = load.i64 %loc_11, align 8
    %t154 = const.i64 1
    %t155 = const.i32 52
    %t156 = zext.i64 %t155
    %t157 = shl.i64 %t154, %t156
    %t158 = or.i64 %t153, %t157
    jmp cond_end_32(%t158)
cond_e_31:
    %t159 = load.i64 %loc_11, align 8
    jmp cond_end_32(%t159)
cond_end_32 (%t160: i64):
    store.i64 %t160, %loc_7, align 8
    %t161 = load.i32 %loc_12, align 4
    %t162 = cmp_ne.i32 %t161, 0
    %t163 = cmp_ne.i8 %t162, 0
    br %t163, cond_t_33, cond_e_34
cond_t_33:
    %t164 = load.i64 %loc_10, align 8
    %t165 = const.i64 1
    %t166 = const.i32 52
    %t167 = zext.i64 %t166
    %t168 = shl.i64 %t165, %t167
    %t169 = or.i64 %t164, %t168
    jmp cond_end_35(%t169)
cond_e_34:
    %t170 = load.i64 %loc_10, align 8
    jmp cond_end_35(%t170)
cond_end_35 (%t171: i64):
    store.i64 %t171, %loc_6, align 8
    jmp for_cond_36
for_cond_36:
    %t172 = load.i64 %loc_7, align 8
    %t173 = const.i64 1
    %t174 = const.i32 52
    %t175 = zext.i64 %t174
    %t176 = shl.i64 %t173, %t175
    %t177 = and.i64 %t172, %t176
    %t178 = const.i64 0
    %t179 = cmp_eq.i64 %t177, %t178
    %t180 = zext.i32 %t179
    %t181 = cmp_ne.i32 %t180, 0
    %t182 = cmp_eq.i8 %t181, 0
    br %t182, brk_36, for_body_36
for_body_36:
    %t183 = load.i64 %loc_7, align 8
    %t184 = const.i32 1
    %t185 = zext.i64 %t184
    %t186 = shl.i64 %t183, %t185
    store.i64 %t186, %loc_7, align 8
    %t187 = load.i32 %loc_9, align 4
    %t188 = const.i32 4294967295
    %t189 = add.i32 %t187, %t188
    store.i32 %t189, %loc_9, align 4
    %t190 = const.i32 1
    %t191 = add.i32 %t189, %t190
    jmp cont_36
cont_36:
    jmp for_cond_36
brk_36:
    jmp for_cond_37
for_cond_37:
    %t192 = load.i64 %loc_6, align 8
    %t193 = const.i64 1
    %t194 = const.i32 52
    %t195 = zext.i64 %t194
    %t196 = shl.i64 %t193, %t195
    %t197 = and.i64 %t192, %t196
    %t198 = const.i64 0
    %t199 = cmp_eq.i64 %t197, %t198
    %t200 = zext.i32 %t199
    %t201 = cmp_ne.i32 %t200, 0
    %t202 = cmp_eq.i8 %t201, 0
    br %t202, brk_37, for_body_37
for_body_37:
    %t203 = load.i64 %loc_6, align 8
    %t204 = const.i32 1
    %t205 = zext.i64 %t204
    %t206 = shl.i64 %t203, %t205
    store.i64 %t206, %loc_6, align 8
    %t207 = load.i32 %loc_8, align 4
    %t208 = const.i32 4294967295
    %t209 = add.i32 %t207, %t208
    store.i32 %t209, %loc_8, align 4
    %t210 = const.i32 1
    %t211 = add.i32 %t209, %t210
    jmp cont_37
cont_37:
    jmp for_cond_37
brk_37:
    %t212 = const.i64 0
    store.i64 %t212, %loc_5, align 8
    %t213 = const.i64 0
    store.i64 %t213, %loc_4, align 8
    %t214 = load.i64 %loc_7, align 8
    %t215 = load.i64 %loc_6, align 8
    %t216 = ptr_add.i64 %loc_5, 0
    %t217 = ptr_add.i64 %loc_4, 0
    call @u64_mul_wide(%t214, %t215, %t216, %t217)
    %t218 = load.i32 %loc_9, align 4
    %t219 = load.i32 %loc_8, align 4
    %t220 = add.i32 %t218, %t219
    %t221 = const.i32 1023
    %t222 = sub.i32 %t220, %t221
    store.i32 %t222, %loc_3, align 4
    %t223 = const.i64 0
    store.i64 %t223, %loc_2, align 8
    %t224 = load.i64 %loc_4, align 8
    %t225 = const.i64 1
    %t226 = const.i32 41
    %t227 = zext.i64 %t226
    %t228 = shl.i64 %t225, %t227
    %t229 = and.i64 %t224, %t228
    %t230 = cmp_ne.i64 %t229, 0
    %t231 = cmp_ne.i8 %t230, 0
    br %t231, if_t_38, if_e_38
if_t_38:
    %t232 = load.i64 %loc_4, align 8
    %t233 = const.i32 14
    %t234 = zext.i64 %t233
    %t235 = shl.i64 %t232, %t234
    %t236 = load.i64 %loc_5, align 8
    %t237 = const.i32 50
    %t238 = zext.i64 %t237
    %t239 = shr.i64 %t236, %t238
    %t240 = or.i64 %t235, %t239
    %t241 = load.i64 %loc_5, align 8
    %t242 = const.i64 1
    %t243 = const.i32 50
    %t244 = zext.i64 %t243
    %t245 = shl.i64 %t242, %t244
    %t246 = const.i64 1
    %t247 = sub.i64 %t245, %t246
    %t248 = and.i64 %t241, %t247
    %t249 = cmp_ne.i64 %t248, 0
    %t250 = cmp_ne.i8 %t249, 0
    br %t250, cond_t_39, cond_e_40
cond_t_39:
    %t251 = const.i64 1
    jmp cond_end_41(%t251)
cond_e_40:
    %t252 = const.i64 0
    jmp cond_end_41(%t252)
cond_end_41 (%t253: i64):
    %t254 = or.i64 %t240, %t253
    store.i64 %t254, %loc_2, align 8
    %t255 = load.i32 %loc_3, align 4
    %t256 = const.i32 1
    %t257 = add.i32 %t255, %t256
    store.i32 %t257, %loc_3, align 4
    %t258 = const.i32 4294967295
    %t259 = add.i32 %t257, %t258
    jmp if_end_38
if_e_38:
    %t260 = load.i64 %loc_4, align 8
    %t261 = const.i32 15
    %t262 = zext.i64 %t261
    %t263 = shl.i64 %t260, %t262
    %t264 = load.i64 %loc_5, align 8
    %t265 = const.i32 49
    %t266 = zext.i64 %t265
    %t267 = shr.i64 %t264, %t266
    %t268 = or.i64 %t263, %t267
    %t269 = load.i64 %loc_5, align 8
    %t270 = const.i64 1
    %t271 = const.i32 49
    %t272 = zext.i64 %t271
    %t273 = shl.i64 %t270, %t272
    %t274 = const.i64 1
    %t275 = sub.i64 %t273, %t274
    %t276 = and.i64 %t269, %t275
    %t277 = cmp_ne.i64 %t276, 0
    %t278 = cmp_ne.i8 %t277, 0
    br %t278, cond_t_42, cond_e_43
cond_t_42:
    %t279 = const.i64 1
    jmp cond_end_44(%t279)
cond_e_43:
    %t280 = const.i64 0
    jmp cond_end_44(%t280)
cond_end_44 (%t281: i64):
    %t282 = or.i64 %t268, %t281
    store.i64 %t282, %loc_2, align 8
    jmp if_end_38
if_end_38:
    %t283 = load.i64 %loc_14, align 8
    %t284 = load.i32 %loc_3, align 4
    %t285 = load.i64 %loc_2, align 8
    %t286 = call @pack_df(%t283, %t284, %t285)
    ret %t286
.endproc

.proc export @__divdf3 (%p_0: i64, %p_1: i64) : i64, cc "c"
entry:
    %loc_0 = alloca i64, align 8
    store.i64 %p_0, %loc_0, align 8
    %loc_1 = alloca i64, align 8
    store.i64 %p_1, %loc_1, align 8
    %loc_2 = alloca i64, align 8
    %loc_3 = alloca i64, align 8
    %loc_4 = alloca i32, align 4
    %loc_5 = alloca i64, align 8
    %loc_6 = alloca i64, align 8
    %loc_7 = alloca i32, align 4
    %loc_8 = alloca i32, align 4
    %loc_9 = alloca i64, align 8
    %loc_10 = alloca i64, align 8
    %loc_11 = alloca i32, align 4
    %loc_12 = alloca i32, align 4
    %loc_13 = alloca i64, align 8
    %loc_14 = alloca i32, align 4
    %t0 = load.i64 %loc_0, align 8
    %t1 = load.i64 %loc_1, align 8
    %t2 = xor.i64 %t0, %t1
    %t3 = const.i32 63
    %t4 = zext.i64 %t3
    %t5 = shr.i64 %t2, %t4
    store.i64 %t5, %loc_13, align 8
    %t6 = load.i64 %loc_0, align 8
    %t7 = const.i32 52
    %t8 = zext.i64 %t7
    %t9 = shr.i64 %t6, %t8
    %t10 = const.i64 2047
    %t11 = and.i64 %t9, %t10
    %t12 = trunc.i32 %t11
    store.i32 %t12, %loc_12, align 4
    %t13 = load.i64 %loc_1, align 8
    %t14 = const.i32 52
    %t15 = zext.i64 %t14
    %t16 = shr.i64 %t13, %t15
    %t17 = const.i64 2047
    %t18 = and.i64 %t16, %t17
    %t19 = trunc.i32 %t18
    store.i32 %t19, %loc_11, align 4
    %t20 = load.i64 %loc_0, align 8
    %t21 = const.i64 4503599627370495
    %t22 = and.i64 %t20, %t21
    store.i64 %t22, %loc_10, align 8
    %t23 = load.i64 %loc_1, align 8
    %t24 = const.i64 4503599627370495
    %t25 = and.i64 %t23, %t24
    store.i64 %t25, %loc_9, align 8
    %t26 = load.i32 %loc_12, align 4
    %t27 = const.i32 2047
    %t28 = cmp_eq.i32 %t26, %t27
    %t29 = zext.i32 %t28
    %t30 = cmp_ne.i32 %t29, 0
    br %t30, land_r_3, land_end_4(0)
land_r_3:
    %t31 = load.i64 %loc_10, align 8
    %t32 = const.i64 0
    %t33 = cmp_ne.i64 %t31, %t32
    %t34 = zext.i32 %t33
    %t35 = cmp_ne.i32 %t34, 0
    jmp land_end_4(%t35)
land_end_4 (%t36: i8):
    %t37 = zext.i32 %t36
    %t38 = cmp_ne.i32 %t37, 0
    br %t38, lor_end_2(1), lor_r_1
lor_r_1:
    %t39 = load.i32 %loc_11, align 4
    %t40 = const.i32 2047
    %t41 = cmp_eq.i32 %t39, %t40
    %t42 = zext.i32 %t41
    %t43 = cmp_ne.i32 %t42, 0
    br %t43, land_r_5, land_end_6(0)
land_r_5:
    %t44 = load.i64 %loc_9, align 8
    %t45 = const.i64 0
    %t46 = cmp_ne.i64 %t44, %t45
    %t47 = zext.i32 %t46
    %t48 = cmp_ne.i32 %t47, 0
    jmp land_end_6(%t48)
land_end_6 (%t49: i8):
    %t50 = zext.i32 %t49
    %t51 = cmp_ne.i32 %t50, 0
    jmp lor_end_2(%t51)
lor_end_2 (%t52: i8):
    %t53 = zext.i32 %t52
    %t54 = cmp_ne.i32 %t53, 0
    br %t54, if_t_0, if_end_0
if_t_0:
    %t55 = const.i64 9221120237041090560
    ret %t55
if_end_0:
    %t56 = load.i32 %loc_12, align 4
    %t57 = const.i32 2047
    %t58 = cmp_eq.i32 %t56, %t57
    %t59 = zext.i32 %t58
    %t60 = cmp_ne.i32 %t59, 0
    br %t60, if_t_7, if_end_7
if_t_7:
    %t61 = load.i32 %loc_11, align 4
    %t62 = const.i32 2047
    %t63 = cmp_eq.i32 %t61, %t62
    %t64 = zext.i32 %t63
    %t65 = cmp_ne.i32 %t64, 0
    br %t65, if_t_8, if_end_8
if_t_8:
    %t66 = const.i64 9221120237041090560
    ret %t66
if_end_8:
    %t67 = load.i64 %loc_13, align 8
    %t68 = const.i32 63
    %t69 = zext.i64 %t68
    %t70 = shl.i64 %t67, %t69
    %t71 = const.i64 9218868437227405312
    %t72 = or.i64 %t70, %t71
    ret %t72
if_end_7:
    %t73 = load.i32 %loc_11, align 4
    %t74 = const.i32 2047
    %t75 = cmp_eq.i32 %t73, %t74
    %t76 = zext.i32 %t75
    %t77 = cmp_ne.i32 %t76, 0
    br %t77, if_t_9, if_end_9
if_t_9:
    %t78 = load.i64 %loc_13, align 8
    %t79 = const.i32 63
    %t80 = zext.i64 %t79
    %t81 = shl.i64 %t78, %t80
    ret %t81
if_end_9:
    %t82 = load.i32 %loc_11, align 4
    %t83 = const.i32 0
    %t84 = cmp_eq.i32 %t82, %t83
    %t85 = zext.i32 %t84
    %t86 = cmp_ne.i32 %t85, 0
    br %t86, land_r_11, land_end_12(0)
land_r_11:
    %t87 = load.i64 %loc_9, align 8
    %t88 = const.i64 0
    %t89 = cmp_eq.i64 %t87, %t88
    %t90 = zext.i32 %t89
    %t91 = cmp_ne.i32 %t90, 0
    jmp land_end_12(%t91)
land_end_12 (%t92: i8):
    %t93 = zext.i32 %t92
    %t94 = cmp_ne.i32 %t93, 0
    br %t94, if_t_10, if_end_10
if_t_10:
    %t95 = load.i32 %loc_12, align 4
    %t96 = const.i32 0
    %t97 = cmp_eq.i32 %t95, %t96
    %t98 = zext.i32 %t97
    %t99 = cmp_ne.i32 %t98, 0
    br %t99, land_r_14, land_end_15(0)
land_r_14:
    %t100 = load.i64 %loc_10, align 8
    %t101 = const.i64 0
    %t102 = cmp_eq.i64 %t100, %t101
    %t103 = zext.i32 %t102
    %t104 = cmp_ne.i32 %t103, 0
    jmp land_end_15(%t104)
land_end_15 (%t105: i8):
    %t106 = zext.i32 %t105
    %t107 = cmp_ne.i32 %t106, 0
    br %t107, if_t_13, if_end_13
if_t_13:
    %t108 = const.i64 9221120237041090560
    ret %t108
if_end_13:
    %t109 = load.i64 %loc_13, align 8
    %t110 = const.i32 63
    %t111 = zext.i64 %t110
    %t112 = shl.i64 %t109, %t111
    %t113 = const.i64 9218868437227405312
    %t114 = or.i64 %t112, %t113
    ret %t114
if_end_10:
    %t115 = load.i32 %loc_12, align 4
    %t116 = const.i32 0
    %t117 = cmp_eq.i32 %t115, %t116
    %t118 = zext.i32 %t117
    %t119 = cmp_ne.i32 %t118, 0
    br %t119, land_r_17, land_end_18(0)
land_r_17:
    %t120 = load.i64 %loc_10, align 8
    %t121 = const.i64 0
    %t122 = cmp_eq.i64 %t120, %t121
    %t123 = zext.i32 %t122
    %t124 = cmp_ne.i32 %t123, 0
    jmp land_end_18(%t124)
land_end_18 (%t125: i8):
    %t126 = zext.i32 %t125
    %t127 = cmp_ne.i32 %t126, 0
    br %t127, if_t_16, if_end_16
if_t_16:
    %t128 = load.i64 %loc_13, align 8
    %t129 = const.i32 63
    %t130 = zext.i64 %t129
    %t131 = shl.i64 %t128, %t130
    ret %t131
if_end_16:
    %t132 = load.i32 %loc_12, align 4
    %t133 = cmp_ne.i32 %t132, 0
    %t134 = cmp_ne.i8 %t133, 0
    br %t134, cond_t_19, cond_e_20
cond_t_19:
    %t135 = load.i32 %loc_12, align 4
    jmp cond_end_21(%t135)
cond_e_20:
    %t136 = const.i32 1
    jmp cond_end_21(%t136)
cond_end_21 (%t137: i32):
    store.i32 %t137, %loc_8, align 4
    %t138 = load.i32 %loc_11, align 4
    %t139 = cmp_ne.i32 %t138, 0
    %t140 = cmp_ne.i8 %t139, 0
    br %t140, cond_t_22, cond_e_23
cond_t_22:
    %t141 = load.i32 %loc_11, align 4
    jmp cond_end_24(%t141)
cond_e_23:
    %t142 = const.i32 1
    jmp cond_end_24(%t142)
cond_end_24 (%t143: i32):
    store.i32 %t143, %loc_7, align 4
    %t144 = load.i32 %loc_12, align 4
    %t145 = cmp_ne.i32 %t144, 0
    %t146 = cmp_ne.i8 %t145, 0
    br %t146, cond_t_25, cond_e_26
cond_t_25:
    %t147 = load.i64 %loc_10, align 8
    %t148 = const.i64 1
    %t149 = const.i32 52
    %t150 = zext.i64 %t149
    %t151 = shl.i64 %t148, %t150
    %t152 = or.i64 %t147, %t151
    jmp cond_end_27(%t152)
cond_e_26:
    %t153 = load.i64 %loc_10, align 8
    jmp cond_end_27(%t153)
cond_end_27 (%t154: i64):
    store.i64 %t154, %loc_6, align 8
    %t155 = load.i32 %loc_11, align 4
    %t156 = cmp_ne.i32 %t155, 0
    %t157 = cmp_ne.i8 %t156, 0
    br %t157, cond_t_28, cond_e_29
cond_t_28:
    %t158 = load.i64 %loc_9, align 8
    %t159 = const.i64 1
    %t160 = const.i32 52
    %t161 = zext.i64 %t160
    %t162 = shl.i64 %t159, %t161
    %t163 = or.i64 %t158, %t162
    jmp cond_end_30(%t163)
cond_e_29:
    %t164 = load.i64 %loc_9, align 8
    jmp cond_end_30(%t164)
cond_end_30 (%t165: i64):
    store.i64 %t165, %loc_5, align 8
    jmp for_cond_31
for_cond_31:
    %t166 = load.i64 %loc_6, align 8
    %t167 = const.i64 1
    %t168 = const.i32 52
    %t169 = zext.i64 %t168
    %t170 = shl.i64 %t167, %t169
    %t171 = and.i64 %t166, %t170
    %t172 = const.i64 0
    %t173 = cmp_eq.i64 %t171, %t172
    %t174 = zext.i32 %t173
    %t175 = cmp_ne.i32 %t174, 0
    %t176 = cmp_eq.i8 %t175, 0
    br %t176, brk_31, for_body_31
for_body_31:
    %t177 = load.i64 %loc_6, align 8
    %t178 = const.i32 1
    %t179 = zext.i64 %t178
    %t180 = shl.i64 %t177, %t179
    store.i64 %t180, %loc_6, align 8
    %t181 = load.i32 %loc_8, align 4
    %t182 = const.i32 4294967295
    %t183 = add.i32 %t181, %t182
    store.i32 %t183, %loc_8, align 4
    %t184 = const.i32 1
    %t185 = add.i32 %t183, %t184
    jmp cont_31
cont_31:
    jmp for_cond_31
brk_31:
    jmp for_cond_32
for_cond_32:
    %t186 = load.i64 %loc_5, align 8
    %t187 = const.i64 1
    %t188 = const.i32 52
    %t189 = zext.i64 %t188
    %t190 = shl.i64 %t187, %t189
    %t191 = and.i64 %t186, %t190
    %t192 = const.i64 0
    %t193 = cmp_eq.i64 %t191, %t192
    %t194 = zext.i32 %t193
    %t195 = cmp_ne.i32 %t194, 0
    %t196 = cmp_eq.i8 %t195, 0
    br %t196, brk_32, for_body_32
for_body_32:
    %t197 = load.i64 %loc_5, align 8
    %t198 = const.i32 1
    %t199 = zext.i64 %t198
    %t200 = shl.i64 %t197, %t199
    store.i64 %t200, %loc_5, align 8
    %t201 = load.i32 %loc_7, align 4
    %t202 = const.i32 4294967295
    %t203 = add.i32 %t201, %t202
    store.i32 %t203, %loc_7, align 4
    %t204 = const.i32 1
    %t205 = add.i32 %t203, %t204
    jmp cont_32
cont_32:
    jmp for_cond_32
brk_32:
    %t206 = load.i32 %loc_8, align 4
    %t207 = load.i32 %loc_7, align 4
    %t208 = sub.i32 %t206, %t207
    %t209 = const.i32 1023
    %t210 = add.i32 %t208, %t209
    store.i32 %t210, %loc_4, align 4
    %t211 = load.i64 %loc_6, align 8
    %t212 = load.i64 %loc_5, align 8
    %t213 = cmp_lt_u.i64 %t211, %t212
    %t214 = zext.i32 %t213
    %t215 = cmp_ne.i32 %t214, 0
    br %t215, if_t_33, if_end_33
if_t_33:
    %t216 = load.i64 %loc_6, align 8
    %t217 = const.i32 1
    %t218 = zext.i64 %t217
    %t219 = shl.i64 %t216, %t218
    store.i64 %t219, %loc_6, align 8
    %t220 = load.i32 %loc_4, align 4
    %t221 = const.i32 4294967295
    %t222 = add.i32 %t220, %t221
    store.i32 %t222, %loc_4, align 4
    %t223 = const.i32 1
    %t224 = add.i32 %t222, %t223
    jmp if_end_33
if_end_33:
    %t225 = const.i64 0
    store.i64 %t225, %loc_3, align 8
    %t226 = load.i64 %loc_6, align 8
    store.i64 %t226, %loc_2, align 8
    %t227 = const.i32 55
    store.i32 %t227, %loc_14, align 4
    jmp for_cond_34
for_cond_34:
    %t228 = load.i32 %loc_14, align 4
    %t229 = const.i32 0
    %t230 = cmp_ge_s.i32 %t228, %t229
    %t231 = zext.i32 %t230
    %t232 = cmp_ne.i32 %t231, 0
    %t233 = cmp_eq.i8 %t232, 0
    br %t233, brk_34, for_body_34
for_body_34:
    %t234 = load.i64 %loc_2, align 8
    %t235 = load.i64 %loc_5, align 8
    %t236 = cmp_ge_u.i64 %t234, %t235
    %t237 = zext.i32 %t236
    %t238 = cmp_ne.i32 %t237, 0
    br %t238, if_t_35, if_end_35
if_t_35:
    %t239 = load.i64 %loc_2, align 8
    %t240 = load.i64 %loc_5, align 8
    %t241 = sub.i64 %t239, %t240
    store.i64 %t241, %loc_2, align 8
    %t242 = load.i64 %loc_3, align 8
    %t243 = const.i64 1
    %t244 = load.i32 %loc_14, align 4
    %t245 = zext.i64 %t244
    %t246 = shl.i64 %t243, %t245
    %t247 = or.i64 %t242, %t246
    store.i64 %t247, %loc_3, align 8
    jmp if_end_35
if_end_35:
    %t248 = load.i64 %loc_2, align 8
    %t249 = const.i32 1
    %t250 = zext.i64 %t249
    %t251 = shl.i64 %t248, %t250
    store.i64 %t251, %loc_2, align 8
    jmp cont_34
cont_34:
    %t252 = load.i32 %loc_14, align 4
    %t253 = const.i32 1
    %t254 = sub.i32 %t252, %t253
    store.i32 %t254, %loc_14, align 4
    jmp for_cond_34
brk_34:
    %t255 = load.i64 %loc_2, align 8
    %t256 = const.i64 0
    %t257 = cmp_ne.i64 %t255, %t256
    %t258 = zext.i32 %t257
    %t259 = cmp_ne.i32 %t258, 0
    br %t259, if_t_36, if_end_36
if_t_36:
    %t260 = load.i64 %loc_3, align 8
    %t261 = const.i64 1
    %t262 = or.i64 %t260, %t261
    store.i64 %t262, %loc_3, align 8
    jmp if_end_36
if_end_36:
    %t263 = load.i64 %loc_13, align 8
    %t264 = load.i32 %loc_4, align 4
    %t265 = load.i64 %loc_3, align 8
    %t266 = call @pack_df(%t263, %t264, %t265)
    ret %t266
.endproc

.proc export @__pir_fcmp_df (%p_0: i64, %p_1: i64) : i8, cc "c", signext
entry:
    %loc_0 = alloca i64, align 8
    store.i64 %p_0, %loc_0, align 8
    %loc_1 = alloca i64, align 8
    store.i64 %p_1, %loc_1, align 8
    %loc_2 = alloca i64, align 8
    %loc_3 = alloca i64, align 8
    %loc_4 = alloca i64, align 8
    %loc_5 = alloca i64, align 8
    %t0 = load.i64 %loc_0, align 8
    %t1 = const.i64 9223372036854775807
    %t2 = and.i64 %t0, %t1
    store.i64 %t2, %loc_5, align 8
    %t3 = load.i64 %loc_1, align 8
    %t4 = const.i64 9223372036854775807
    %t5 = and.i64 %t3, %t4
    store.i64 %t5, %loc_4, align 8
    %t6 = load.i64 %loc_5, align 8
    %t7 = const.i64 9218868437227405312
    %t8 = cmp_gt_u.i64 %t6, %t7
    %t9 = zext.i32 %t8
    %t10 = cmp_ne.i32 %t9, 0
    br %t10, lor_end_2(1), lor_r_1
lor_r_1:
    %t11 = load.i64 %loc_4, align 8
    %t12 = const.i64 9218868437227405312
    %t13 = cmp_gt_u.i64 %t11, %t12
    %t14 = zext.i32 %t13
    %t15 = cmp_ne.i32 %t14, 0
    jmp lor_end_2(%t15)
lor_end_2 (%t16: i8):
    %t17 = zext.i32 %t16
    %t18 = cmp_ne.i32 %t17, 0
    br %t18, if_t_0, if_end_0
if_t_0:
    %t19 = const.i8 2
    ret %t19
if_end_0:
    %t20 = load.i64 %loc_5, align 8
    %t21 = const.i64 0
    %t22 = cmp_eq.i64 %t20, %t21
    %t23 = zext.i32 %t22
    %t24 = cmp_ne.i32 %t23, 0
    br %t24, land_r_4, land_end_5(0)
land_r_4:
    %t25 = load.i64 %loc_4, align 8
    %t26 = const.i64 0
    %t27 = cmp_eq.i64 %t25, %t26
    %t28 = zext.i32 %t27
    %t29 = cmp_ne.i32 %t28, 0
    jmp land_end_5(%t29)
land_end_5 (%t30: i8):
    %t31 = zext.i32 %t30
    %t32 = cmp_ne.i32 %t31, 0
    br %t32, if_t_3, if_end_3
if_t_3:
    %t33 = const.i8 0
    ret %t33
if_end_3:
    %t34 = load.i64 %loc_0, align 8
    %t35 = load.i64 %loc_1, align 8
    %t36 = cmp_eq.i64 %t34, %t35
    %t37 = zext.i32 %t36
    %t38 = cmp_ne.i32 %t37, 0
    br %t38, if_t_6, if_end_6
if_t_6:
    %t39 = const.i8 0
    ret %t39
if_end_6:
    %t40 = load.i64 %loc_0, align 8
    %t41 = const.i32 63
    %t42 = zext.i64 %t41
    %t43 = shr.i64 %t40, %t42
    store.i64 %t43, %loc_3, align 8
    %t44 = load.i64 %loc_1, align 8
    %t45 = const.i32 63
    %t46 = zext.i64 %t45
    %t47 = shr.i64 %t44, %t46
    store.i64 %t47, %loc_2, align 8
    %t48 = load.i64 %loc_3, align 8
    %t49 = load.i64 %loc_2, align 8
    %t50 = cmp_ne.i64 %t48, %t49
    %t51 = zext.i32 %t50
    %t52 = cmp_ne.i32 %t51, 0
    br %t52, if_t_7, if_end_7
if_t_7:
    %t53 = load.i64 %loc_3, align 8
    %t54 = cmp_ne.i64 %t53, 0
    %t55 = cmp_ne.i8 %t54, 0
    br %t55, cond_t_8, cond_e_9
cond_t_8:
    %t56 = const.i32 1
    %t57 = sub.i32 0, %t56
    jmp cond_end_10(%t57)
cond_e_9:
    %t58 = const.i32 1
    jmp cond_end_10(%t58)
cond_end_10 (%t59: i32):
    %t60 = trunc.i8 %t59
    ret %t60
if_end_7:
    %t61 = load.i64 %loc_3, align 8
    %t62 = cmp_ne.i64 %t61, 0
    %t63 = cmp_ne.i8 %t62, 0
    br %t63, if_t_11, if_end_11
if_t_11:
    %t64 = load.i64 %loc_5, align 8
    %t65 = load.i64 %loc_4, align 8
    %t66 = cmp_gt_u.i64 %t64, %t65
    %t67 = zext.i32 %t66
    %t68 = cmp_ne.i32 %t67, 0
    br %t68, cond_t_12, cond_e_13
cond_t_12:
    %t69 = const.i32 1
    %t70 = sub.i32 0, %t69
    jmp cond_end_14(%t70)
cond_e_13:
    %t71 = const.i32 1
    jmp cond_end_14(%t71)
cond_end_14 (%t72: i32):
    %t73 = trunc.i8 %t72
    ret %t73
if_end_11:
    %t74 = load.i64 %loc_5, align 8
    %t75 = load.i64 %loc_4, align 8
    %t76 = cmp_lt_u.i64 %t74, %t75
    %t77 = zext.i32 %t76
    %t78 = cmp_ne.i32 %t77, 0
    br %t78, cond_t_15, cond_e_16
cond_t_15:
    %t79 = const.i32 1
    %t80 = sub.i32 0, %t79
    jmp cond_end_17(%t80)
cond_e_16:
    %t81 = const.i32 1
    jmp cond_end_17(%t81)
cond_end_17 (%t82: i32):
    %t83 = trunc.i8 %t82
    ret %t83
.endproc

.proc export @__extendsfdf2 (%p_0: i32) : i64, cc "c"
entry:
    %loc_0 = alloca i32, align 4
    store.i32 %p_0, %loc_0, align 4
    %loc_1 = alloca i64, align 8
    %loc_2 = alloca i32, align 4
    %loc_3 = alloca i32, align 4
    %loc_4 = alloca i64, align 8
    %loc_5 = alloca i64, align 8
    %loc_6 = alloca i32, align 4
    %t0 = load.i32 %loc_0, align 4
    %t1 = const.i32 31
    %t2 = shr.i32 %t0, %t1
    %t3 = zext.i64 %t2
    store.i64 %t3, %loc_4, align 8
    %t4 = load.i32 %loc_0, align 4
    %t5 = const.i32 23
    %t6 = shr.i32 %t4, %t5
    %t7 = const.i32 255
    %t8 = and.i32 %t6, %t7
    store.i32 %t8, %loc_3, align 4
    %t9 = load.i32 %loc_0, align 4
    %t10 = const.i32 8388607
    %t11 = and.i32 %t9, %t10
    store.i32 %t11, %loc_2, align 4
    %t12 = load.i32 %loc_3, align 4
    %t13 = const.i32 255
    %t14 = cmp_eq.i32 %t12, %t13
    %t15 = zext.i32 %t14
    %t16 = cmp_ne.i32 %t15, 0
    br %t16, if_t_0, if_end_0
if_t_0:
    %t17 = load.i32 %loc_2, align 4
    %t18 = const.i32 0
    %t19 = cmp_ne.i32 %t17, %t18
    %t20 = zext.i32 %t19
    %t21 = cmp_ne.i32 %t20, 0
    br %t21, if_t_1, if_end_1
if_t_1:
    %t22 = const.i64 9221120237041090560
    ret %t22
if_end_1:
    %t23 = load.i64 %loc_4, align 8
    %t24 = const.i32 63
    %t25 = zext.i64 %t24
    %t26 = shl.i64 %t23, %t25
    %t27 = const.i64 9218868437227405312
    %t28 = or.i64 %t26, %t27
    ret %t28
if_end_0:
    %t29 = load.i32 %loc_3, align 4
    %t30 = const.i32 0
    %t31 = cmp_eq.i32 %t29, %t30
    %t32 = zext.i32 %t31
    %t33 = cmp_ne.i32 %t32, 0
    br %t33, if_t_2, if_end_2
if_t_2:
    %t34 = load.i32 %loc_2, align 4
    %t35 = const.i32 0
    %t36 = cmp_eq.i32 %t34, %t35
    %t37 = zext.i32 %t36
    %t38 = cmp_ne.i32 %t37, 0
    br %t38, if_t_3, if_end_3
if_t_3:
    %t39 = load.i64 %loc_4, align 8
    %t40 = const.i32 63
    %t41 = zext.i64 %t40
    %t42 = shl.i64 %t39, %t41
    ret %t42
if_end_3:
    %t43 = const.i32 1
    %t44 = const.i32 127
    %t45 = sub.i32 %t43, %t44
    %t46 = const.i32 1023
    %t47 = add.i32 %t45, %t46
    store.i32 %t47, %loc_6, align 4
    %t48 = load.i32 %loc_2, align 4
    %t49 = zext.i64 %t48
    store.i64 %t49, %loc_5, align 8
    jmp for_cond_4
for_cond_4:
    %t50 = load.i64 %loc_5, align 8
    %t51 = const.i64 8388608
    %t52 = and.i64 %t50, %t51
    %t53 = const.i64 0
    %t54 = cmp_eq.i64 %t52, %t53
    %t55 = zext.i32 %t54
    %t56 = cmp_ne.i32 %t55, 0
    %t57 = cmp_eq.i8 %t56, 0
    br %t57, brk_4, for_body_4
for_body_4:
    %t58 = load.i64 %loc_5, align 8
    %t59 = const.i32 1
    %t60 = zext.i64 %t59
    %t61 = shl.i64 %t58, %t60
    store.i64 %t61, %loc_5, align 8
    %t62 = load.i32 %loc_6, align 4
    %t63 = const.i32 4294967295
    %t64 = add.i32 %t62, %t63
    store.i32 %t64, %loc_6, align 4
    %t65 = const.i32 1
    %t66 = add.i32 %t64, %t65
    jmp cont_4
cont_4:
    jmp for_cond_4
brk_4:
    %t67 = load.i64 %loc_4, align 8
    %t68 = const.i32 63
    %t69 = zext.i64 %t68
    %t70 = shl.i64 %t67, %t69
    %t71 = load.i32 %loc_6, align 4
    %t72 = sext.i64 %t71
    %t73 = const.i32 52
    %t74 = zext.i64 %t73
    %t75 = shl.i64 %t72, %t74
    %t76 = or.i64 %t70, %t75
    %t77 = load.i64 %loc_5, align 8
    %t78 = const.i64 8388607
    %t79 = and.i64 %t77, %t78
    %t80 = const.i32 29
    %t81 = zext.i64 %t80
    %t82 = shl.i64 %t79, %t81
    %t83 = or.i64 %t76, %t82
    ret %t83
if_end_2:
    %t84 = load.i32 %loc_3, align 4
    %t85 = const.i32 1023
    %t86 = const.i32 127
    %t87 = sub.i32 %t85, %t86
    %t88 = add.i32 %t84, %t87
    %t89 = zext.i64 %t88
    store.i64 %t89, %loc_1, align 8
    %t90 = load.i64 %loc_4, align 8
    %t91 = const.i32 63
    %t92 = zext.i64 %t91
    %t93 = shl.i64 %t90, %t92
    %t94 = load.i64 %loc_1, align 8
    %t95 = const.i32 52
    %t96 = zext.i64 %t95
    %t97 = shl.i64 %t94, %t96
    %t98 = or.i64 %t93, %t97
    %t99 = load.i32 %loc_2, align 4
    %t100 = zext.i64 %t99
    %t101 = const.i32 29
    %t102 = zext.i64 %t101
    %t103 = shl.i64 %t100, %t102
    %t104 = or.i64 %t98, %t103
    ret %t104
.endproc

.proc export @__truncdfsf2 (%p_0: i64) : i32, cc "c"
entry:
    %loc_0 = alloca i64, align 8
    store.i64 %p_0, %loc_0, align 8
    %loc_1 = alloca i64, align 8
    %loc_2 = alloca i32, align 4
    %loc_3 = alloca i64, align 8
    %loc_4 = alloca i32, align 4
    %loc_5 = alloca i32, align 4
    %t0 = load.i64 %loc_0, align 8
    %t1 = const.i32 63
    %t2 = zext.i64 %t1
    %t3 = shr.i64 %t0, %t2
    %t4 = trunc.i32 %t3
    store.i32 %t4, %loc_5, align 4
    %t5 = load.i64 %loc_0, align 8
    %t6 = const.i32 52
    %t7 = zext.i64 %t6
    %t8 = shr.i64 %t5, %t7
    %t9 = const.i64 2047
    %t10 = and.i64 %t8, %t9
    %t11 = trunc.i32 %t10
    store.i32 %t11, %loc_4, align 4
    %t12 = load.i64 %loc_0, align 8
    %t13 = const.i64 4503599627370495
    %t14 = and.i64 %t12, %t13
    store.i64 %t14, %loc_3, align 8
    %t15 = load.i32 %loc_4, align 4
    %t16 = const.i32 2047
    %t17 = cmp_eq.i32 %t15, %t16
    %t18 = zext.i32 %t17
    %t19 = cmp_ne.i32 %t18, 0
    br %t19, if_t_0, if_end_0
if_t_0:
    %t20 = load.i64 %loc_3, align 8
    %t21 = const.i64 0
    %t22 = cmp_ne.i64 %t20, %t21
    %t23 = zext.i32 %t22
    %t24 = cmp_ne.i32 %t23, 0
    br %t24, if_t_1, if_end_1
if_t_1:
    %t25 = const.i32 2143289344
    ret %t25
if_end_1:
    %t26 = load.i32 %loc_5, align 4
    %t27 = const.i32 31
    %t28 = shl.i32 %t26, %t27
    %t29 = const.i32 2139095040
    %t30 = or.i32 %t28, %t29
    ret %t30
if_end_0:
    %t31 = load.i32 %loc_4, align 4
    %t32 = const.i32 0
    %t33 = cmp_eq.i32 %t31, %t32
    %t34 = zext.i32 %t33
    %t35 = cmp_ne.i32 %t34, 0
    br %t35, land_r_3, land_end_4(0)
land_r_3:
    %t36 = load.i64 %loc_3, align 8
    %t37 = const.i64 0
    %t38 = cmp_eq.i64 %t36, %t37
    %t39 = zext.i32 %t38
    %t40 = cmp_ne.i32 %t39, 0
    jmp land_end_4(%t40)
land_end_4 (%t41: i8):
    %t42 = zext.i32 %t41
    %t43 = cmp_ne.i32 %t42, 0
    br %t43, if_t_2, if_end_2
if_t_2:
    %t44 = load.i32 %loc_5, align 4
    %t45 = const.i32 31
    %t46 = shl.i32 %t44, %t45
    ret %t46
if_end_2:
    %t47 = load.i32 %loc_4, align 4
    %t48 = const.i32 1023
    %t49 = sub.i32 %t47, %t48
    %t50 = const.i32 127
    %t51 = add.i32 %t49, %t50
    store.i32 %t51, %loc_2, align 4
    %t52 = load.i32 %loc_4, align 4
    %t53 = cmp_ne.i32 %t52, 0
    %t54 = cmp_ne.i8 %t53, 0
    br %t54, cond_t_5, cond_e_6
cond_t_5:
    %t55 = load.i64 %loc_3, align 8
    %t56 = const.i64 1
    %t57 = const.i32 52
    %t58 = zext.i64 %t57
    %t59 = shl.i64 %t56, %t58
    %t60 = or.i64 %t55, %t59
    jmp cond_end_7(%t60)
cond_e_6:
    %t61 = load.i64 %loc_3, align 8
    jmp cond_end_7(%t61)
cond_end_7 (%t62: i64):
    store.i64 %t62, %loc_1, align 8
    %t63 = load.i32 %loc_5, align 4
    %t64 = load.i32 %loc_2, align 4
    %t65 = load.i64 %loc_1, align 8
    %t66 = const.i32 26
    %t67 = call @rshift_sticky64(%t65, %t66)
    %t68 = trunc.i32 %t67
    %t69 = call @pack_sf(%t63, %t64, %t68)
    ret %t69
.endproc

.proc export @__floatunsisf (%p_0: i32) : i32, cc "c"
entry:
    %loc_0 = alloca i32, align 4
    store.i32 %p_0, %loc_0, align 4
    %loc_1 = alloca i32, align 4
    %loc_2 = alloca i8, align 1
    %t0 = load.i32 %loc_0, align 4
    %t1 = const.i32 0
    %t2 = cmp_eq.i32 %t0, %t1
    %t3 = zext.i32 %t2
    %t4 = cmp_ne.i32 %t3, 0
    br %t4, if_t_0, if_end_0
if_t_0:
    %t5 = const.i32 0
    ret %t5
if_end_0:
    %t6 = load.i32 %loc_0, align 4
    %t7 = call @clz32(%t6)
    store.i8 %t7, %loc_2, align 1
    %t8 = const.i32 127
    %t9 = const.i32 31
    %t10 = load.i8 %loc_2, align 1
    %t11 = zext.i32 %t10
    %t12 = sub.i32 %t9, %t11
    %t13 = add.i32 %t8, %t12
    store.i32 %t13, %loc_1, align 4
    %t14 = const.i32 0
    %t15 = load.i32 %loc_1, align 4
    %t16 = load.i32 %loc_0, align 4
    %t17 = load.i8 %loc_2, align 1
    %t18 = zext.i32 %t17
    %t19 = shl.i32 %t16, %t18
    %t20 = const.i32 5
    %t21 = call @rshift_sticky32(%t19, %t20)
    %t22 = call @pack_sf(%t14, %t15, %t21)
    ret %t22
.endproc

.proc export @__floatsisf (%p_0: i32) : i32, cc "c"
entry:
    %loc_0 = alloca i32, align 4
    store.i32 %p_0, %loc_0, align 4
    %t0 = load.i32 %loc_0, align 4
    %t1 = const.i32 0
    %t2 = cmp_eq.i32 %t0, %t1
    %t3 = zext.i32 %t2
    %t4 = cmp_ne.i32 %t3, 0
    br %t4, if_t_0, if_end_0
if_t_0:
    %t5 = const.i32 0
    ret %t5
if_end_0:
    %t6 = load.i32 %loc_0, align 4
    %t7 = const.i32 0
    %t8 = cmp_lt_s.i32 %t6, %t7
    %t9 = zext.i32 %t8
    %t10 = cmp_ne.i32 %t9, 0
    br %t10, if_t_1, if_end_1
if_t_1:
    %t11 = const.i32 0
    %t12 = load.i32 %loc_0, align 4
    %t13 = sub.i32 %t11, %t12
    %t14 = call @__floatunsisf(%t13)
    %t15 = const.i32 2147483648
    %t16 = or.i32 %t14, %t15
    ret %t16
if_end_1:
    %t17 = load.i32 %loc_0, align 4
    %t18 = call @__floatunsisf(%t17)
    ret %t18
.endproc

.proc export @__floatunsidf (%p_0: i32) : i64, cc "c"
entry:
    %loc_0 = alloca i32, align 4
    store.i32 %p_0, %loc_0, align 4
    %loc_1 = alloca i32, align 4
    %loc_2 = alloca i8, align 1
    %t0 = load.i32 %loc_0, align 4
    %t1 = const.i32 0
    %t2 = cmp_eq.i32 %t0, %t1
    %t3 = zext.i32 %t2
    %t4 = cmp_ne.i32 %t3, 0
    br %t4, if_t_0, if_end_0
if_t_0:
    %t5 = const.i64 0
    ret %t5
if_end_0:
    %t6 = load.i32 %loc_0, align 4
    %t7 = call @clz32(%t6)
    store.i8 %t7, %loc_2, align 1
    %t8 = const.i32 1023
    %t9 = const.i32 31
    %t10 = load.i8 %loc_2, align 1
    %t11 = zext.i32 %t10
    %t12 = sub.i32 %t9, %t11
    %t13 = add.i32 %t8, %t12
    store.i32 %t13, %loc_1, align 4
    %t14 = const.i64 0
    %t15 = load.i32 %loc_1, align 4
    %t16 = load.i32 %loc_0, align 4
    %t17 = load.i8 %loc_2, align 1
    %t18 = zext.i32 %t17
    %t19 = shl.i32 %t16, %t18
    %t20 = zext.i64 %t19
    %t21 = const.i32 24
    %t22 = zext.i64 %t21
    %t23 = shl.i64 %t20, %t22
    %t24 = call @pack_df(%t14, %t15, %t23)
    ret %t24
.endproc

.proc export @__floatsidf (%p_0: i32) : i64, cc "c"
entry:
    %loc_0 = alloca i32, align 4
    store.i32 %p_0, %loc_0, align 4
    %t0 = load.i32 %loc_0, align 4
    %t1 = const.i32 0
    %t2 = cmp_eq.i32 %t0, %t1
    %t3 = zext.i32 %t2
    %t4 = cmp_ne.i32 %t3, 0
    br %t4, if_t_0, if_end_0
if_t_0:
    %t5 = const.i64 0
    ret %t5
if_end_0:
    %t6 = load.i32 %loc_0, align 4
    %t7 = const.i32 0
    %t8 = cmp_lt_s.i32 %t6, %t7
    %t9 = zext.i32 %t8
    %t10 = cmp_ne.i32 %t9, 0
    br %t10, if_t_1, if_end_1
if_t_1:
    %t11 = const.i32 0
    %t12 = load.i32 %loc_0, align 4
    %t13 = sub.i32 %t11, %t12
    %t14 = call @__floatunsidf(%t13)
    %t15 = const.i64 1
    %t16 = const.i32 63
    %t17 = zext.i64 %t16
    %t18 = shl.i64 %t15, %t17
    %t19 = or.i64 %t14, %t18
    ret %t19
if_end_1:
    %t20 = load.i32 %loc_0, align 4
    %t21 = call @__floatunsidf(%t20)
    ret %t21
.endproc

.proc export @__floatundisf (%p_0: i64) : i32, cc "c"
entry:
    %loc_0 = alloca i64, align 8
    store.i64 %p_0, %loc_0, align 8
    %loc_1 = alloca i32, align 4
    %loc_2 = alloca i8, align 1
    %t0 = load.i64 %loc_0, align 8
    %t1 = const.i64 0
    %t2 = cmp_eq.i64 %t0, %t1
    %t3 = zext.i32 %t2
    %t4 = cmp_ne.i32 %t3, 0
    br %t4, if_t_0, if_end_0
if_t_0:
    %t5 = const.i32 0
    ret %t5
if_end_0:
    %t6 = load.i64 %loc_0, align 8
    %t7 = call @clz64(%t6)
    store.i8 %t7, %loc_2, align 1
    %t8 = const.i32 127
    %t9 = const.i32 63
    %t10 = load.i8 %loc_2, align 1
    %t11 = zext.i32 %t10
    %t12 = sub.i32 %t9, %t11
    %t13 = add.i32 %t8, %t12
    store.i32 %t13, %loc_1, align 4
    %t14 = const.i32 0
    %t15 = load.i32 %loc_1, align 4
    %t16 = load.i64 %loc_0, align 8
    %t17 = load.i8 %loc_2, align 1
    %t18 = zext.i64 %t17
    %t19 = shl.i64 %t16, %t18
    %t20 = const.i32 37
    %t21 = call @rshift_sticky64(%t19, %t20)
    %t22 = trunc.i32 %t21
    %t23 = call @pack_sf(%t14, %t15, %t22)
    ret %t23
.endproc

.proc export @__floatdisf (%p_0: i64) : i32, cc "c"
entry:
    %loc_0 = alloca i64, align 8
    store.i64 %p_0, %loc_0, align 8
    %t0 = load.i64 %loc_0, align 8
    %t1 = const.i64 0
    %t2 = cmp_eq.i64 %t0, %t1
    %t3 = zext.i32 %t2
    %t4 = cmp_ne.i32 %t3, 0
    br %t4, if_t_0, if_end_0
if_t_0:
    %t5 = const.i32 0
    ret %t5
if_end_0:
    %t6 = load.i64 %loc_0, align 8
    %t7 = const.i64 0
    %t8 = cmp_lt_s.i64 %t6, %t7
    %t9 = zext.i32 %t8
    %t10 = cmp_ne.i32 %t9, 0
    br %t10, if_t_1, if_end_1
if_t_1:
    %t11 = const.i64 0
    %t12 = load.i64 %loc_0, align 8
    %t13 = sub.i64 %t11, %t12
    %t14 = call @__floatundisf(%t13)
    %t15 = const.i32 2147483648
    %t16 = or.i32 %t14, %t15
    ret %t16
if_end_1:
    %t17 = load.i64 %loc_0, align 8
    %t18 = call @__floatundisf(%t17)
    ret %t18
.endproc

.proc export @__floatundidf (%p_0: i64) : i64, cc "c"
entry:
    %loc_0 = alloca i64, align 8
    store.i64 %p_0, %loc_0, align 8
    %loc_1 = alloca i32, align 4
    %loc_2 = alloca i8, align 1
    %t0 = load.i64 %loc_0, align 8
    %t1 = const.i64 0
    %t2 = cmp_eq.i64 %t0, %t1
    %t3 = zext.i32 %t2
    %t4 = cmp_ne.i32 %t3, 0
    br %t4, if_t_0, if_end_0
if_t_0:
    %t5 = const.i64 0
    ret %t5
if_end_0:
    %t6 = load.i64 %loc_0, align 8
    %t7 = call @clz64(%t6)
    store.i8 %t7, %loc_2, align 1
    %t8 = const.i32 1023
    %t9 = const.i32 63
    %t10 = load.i8 %loc_2, align 1
    %t11 = zext.i32 %t10
    %t12 = sub.i32 %t9, %t11
    %t13 = add.i32 %t8, %t12
    store.i32 %t13, %loc_1, align 4
    %t14 = const.i64 0
    %t15 = load.i32 %loc_1, align 4
    %t16 = load.i64 %loc_0, align 8
    %t17 = load.i8 %loc_2, align 1
    %t18 = zext.i64 %t17
    %t19 = shl.i64 %t16, %t18
    %t20 = const.i32 8
    %t21 = call @rshift_sticky64(%t19, %t20)
    %t22 = call @pack_df(%t14, %t15, %t21)
    ret %t22
.endproc

.proc export @__floatdidf (%p_0: i64) : i64, cc "c"
entry:
    %loc_0 = alloca i64, align 8
    store.i64 %p_0, %loc_0, align 8
    %t0 = load.i64 %loc_0, align 8
    %t1 = const.i64 0
    %t2 = cmp_eq.i64 %t0, %t1
    %t3 = zext.i32 %t2
    %t4 = cmp_ne.i32 %t3, 0
    br %t4, if_t_0, if_end_0
if_t_0:
    %t5 = const.i64 0
    ret %t5
if_end_0:
    %t6 = load.i64 %loc_0, align 8
    %t7 = const.i64 0
    %t8 = cmp_lt_s.i64 %t6, %t7
    %t9 = zext.i32 %t8
    %t10 = cmp_ne.i32 %t9, 0
    br %t10, if_t_1, if_end_1
if_t_1:
    %t11 = const.i64 0
    %t12 = load.i64 %loc_0, align 8
    %t13 = sub.i64 %t11, %t12
    %t14 = call @__floatundidf(%t13)
    %t15 = const.i64 1
    %t16 = const.i32 63
    %t17 = zext.i64 %t16
    %t18 = shl.i64 %t15, %t17
    %t19 = or.i64 %t14, %t18
    ret %t19
if_end_1:
    %t20 = load.i64 %loc_0, align 8
    %t21 = call @__floatundidf(%t20)
    ret %t21
.endproc

.proc @sf_to_u64_trunc (%p_0: i32, %p_1: ptr) : i64, cc "c"
entry:
    %loc_0 = alloca i32, align 4
    store.i32 %p_0, %loc_0, align 4
    %loc_1 = alloca ptr, align 8
    store.ptr %p_1, %loc_1, align 8
    %loc_2 = alloca i64, align 8
    %loc_3 = alloca i32, align 4
    %loc_4 = alloca i32, align 4
    %loc_5 = alloca i32, align 4
    %t0 = load.ptr %loc_1, align 8
    %t1 = load.i32 %loc_0, align 4
    %t2 = const.i32 31
    %t3 = shr.i32 %t1, %t2
    %t4 = trunc.i8 %t3
    store.i8 %t4, %t0, align 1
    %t5 = load.i32 %loc_0, align 4
    %t6 = const.i32 23
    %t7 = shr.i32 %t5, %t6
    %t8 = const.i32 255
    %t9 = and.i32 %t7, %t8
    store.i32 %t9, %loc_5, align 4
    %t10 = load.i32 %loc_0, align 4
    %t11 = const.i32 8388607
    %t12 = and.i32 %t10, %t11
    store.i32 %t12, %loc_4, align 4
    %t13 = load.i32 %loc_5, align 4
    %t14 = const.i32 127
    %t15 = cmp_lt_u.i32 %t13, %t14
    %t16 = zext.i32 %t15
    %t17 = cmp_ne.i32 %t16, 0
    br %t17, if_t_0, if_end_0
if_t_0:
    %t18 = const.i64 0
    ret %t18
if_end_0:
    %t19 = load.i32 %loc_5, align 4
    %t20 = const.i32 127
    %t21 = sub.i32 %t19, %t20
    store.i32 %t21, %loc_3, align 4
    %t22 = load.i32 %loc_3, align 4
    %t23 = const.i32 64
    %t24 = cmp_ge_s.i32 %t22, %t23
    %t25 = zext.i32 %t24
    %t26 = cmp_ne.i32 %t25, 0
    br %t26, if_t_1, if_end_1
if_t_1:
    %t27 = const.i64 18446744073709551615
    ret %t27
if_end_1:
    %t28 = load.i32 %loc_4, align 4
    %t29 = const.i32 8388608
    %t30 = or.i32 %t28, %t29
    %t31 = zext.i64 %t30
    store.i64 %t31, %loc_2, align 8
    %t32 = load.i32 %loc_3, align 4
    %t33 = const.i32 23
    %t34 = cmp_ge_s.i32 %t32, %t33
    %t35 = zext.i32 %t34
    %t36 = cmp_ne.i32 %t35, 0
    br %t36, cond_t_2, cond_e_3
cond_t_2:
    %t37 = load.i64 %loc_2, align 8
    %t38 = load.i32 %loc_3, align 4
    %t39 = const.i32 23
    %t40 = sub.i32 %t38, %t39
    %t41 = zext.i64 %t40
    %t42 = shl.i64 %t37, %t41
    jmp cond_end_4(%t42)
cond_e_3:
    %t43 = load.i64 %loc_2, align 8
    %t44 = const.i32 23
    %t45 = load.i32 %loc_3, align 4
    %t46 = sub.i32 %t44, %t45
    %t47 = zext.i64 %t46
    %t48 = shr.i64 %t43, %t47
    jmp cond_end_4(%t48)
cond_end_4 (%t49: i64):
    ret %t49
.endproc

.proc @df_to_u64_trunc (%p_0: i64, %p_1: ptr) : i64, cc "c"
entry:
    %loc_0 = alloca i64, align 8
    store.i64 %p_0, %loc_0, align 8
    %loc_1 = alloca ptr, align 8
    store.ptr %p_1, %loc_1, align 8
    %loc_2 = alloca i64, align 8
    %loc_3 = alloca i32, align 4
    %loc_4 = alloca i64, align 8
    %loc_5 = alloca i32, align 4
    %t0 = load.ptr %loc_1, align 8
    %t1 = load.i64 %loc_0, align 8
    %t2 = const.i32 63
    %t3 = zext.i64 %t2
    %t4 = shr.i64 %t1, %t3
    %t5 = trunc.i8 %t4
    store.i8 %t5, %t0, align 1
    %t6 = load.i64 %loc_0, align 8
    %t7 = const.i32 52
    %t8 = zext.i64 %t7
    %t9 = shr.i64 %t6, %t8
    %t10 = const.i64 2047
    %t11 = and.i64 %t9, %t10
    %t12 = trunc.i32 %t11
    store.i32 %t12, %loc_5, align 4
    %t13 = load.i64 %loc_0, align 8
    %t14 = const.i64 4503599627370495
    %t15 = and.i64 %t13, %t14
    store.i64 %t15, %loc_4, align 8
    %t16 = load.i32 %loc_5, align 4
    %t17 = const.i32 1023
    %t18 = cmp_lt_u.i32 %t16, %t17
    %t19 = zext.i32 %t18
    %t20 = cmp_ne.i32 %t19, 0
    br %t20, if_t_0, if_end_0
if_t_0:
    %t21 = const.i64 0
    ret %t21
if_end_0:
    %t22 = load.i32 %loc_5, align 4
    %t23 = const.i32 1023
    %t24 = sub.i32 %t22, %t23
    store.i32 %t24, %loc_3, align 4
    %t25 = load.i32 %loc_3, align 4
    %t26 = const.i32 64
    %t27 = cmp_ge_s.i32 %t25, %t26
    %t28 = zext.i32 %t27
    %t29 = cmp_ne.i32 %t28, 0
    br %t29, if_t_1, if_end_1
if_t_1:
    %t30 = const.i64 18446744073709551615
    ret %t30
if_end_1:
    %t31 = load.i64 %loc_4, align 8
    %t32 = const.i64 1
    %t33 = const.i32 52
    %t34 = zext.i64 %t33
    %t35 = shl.i64 %t32, %t34
    %t36 = or.i64 %t31, %t35
    store.i64 %t36, %loc_2, align 8
    %t37 = load.i32 %loc_3, align 4
    %t38 = const.i32 52
    %t39 = cmp_ge_s.i32 %t37, %t38
    %t40 = zext.i32 %t39
    %t41 = cmp_ne.i32 %t40, 0
    br %t41, cond_t_2, cond_e_3
cond_t_2:
    %t42 = load.i64 %loc_2, align 8
    %t43 = load.i32 %loc_3, align 4
    %t44 = const.i32 52
    %t45 = sub.i32 %t43, %t44
    %t46 = zext.i64 %t45
    %t47 = shl.i64 %t42, %t46
    jmp cond_end_4(%t47)
cond_e_3:
    %t48 = load.i64 %loc_2, align 8
    %t49 = const.i32 52
    %t50 = load.i32 %loc_3, align 4
    %t51 = sub.i32 %t49, %t50
    %t52 = zext.i64 %t51
    %t53 = shr.i64 %t48, %t52
    jmp cond_end_4(%t53)
cond_end_4 (%t54: i64):
    ret %t54
.endproc

.proc export @__fixunssfsi (%p_0: i32) : i32, cc "c"
entry:
    %loc_0 = alloca i32, align 4
    store.i32 %p_0, %loc_0, align 4
    %loc_1 = alloca i64, align 8
    %loc_2 = alloca i8, align 1
    %t0 = const.i8 0
    store.i8 %t0, %loc_2, align 1
    %t1 = load.i32 %loc_0, align 4
    %t2 = const.i32 2147483647
    %t3 = and.i32 %t1, %t2
    %t4 = const.i32 2139095040
    %t5 = cmp_gt_u.i32 %t3, %t4
    %t6 = zext.i32 %t5
    %t7 = cmp_ne.i32 %t6, 0
    br %t7, if_t_0, if_end_0
if_t_0:
    %t8 = const.i32 0
    ret %t8
if_end_0:
    %t9 = load.i32 %loc_0, align 4
    %t10 = ptr_add.i64 %loc_2, 0
    %t11 = call @sf_to_u64_trunc(%t9, %t10)
    store.i64 %t11, %loc_1, align 8
    %t12 = load.i8 %loc_2, align 1
    %t13 = cmp_ne.i8 %t12, 0
    %t14 = cmp_ne.i8 %t13, 0
    br %t14, cond_t_1, cond_e_2
cond_t_1:
    %t15 = const.i32 0
    jmp cond_end_3(%t15)
cond_e_2:
    %t16 = load.i64 %loc_1, align 8
    %t17 = const.i64 4294967295
    %t18 = cmp_gt_u.i64 %t16, %t17
    %t19 = zext.i32 %t18
    %t20 = cmp_ne.i32 %t19, 0
    br %t20, cond_t_4, cond_e_5
cond_t_4:
    %t21 = const.i32 4294967295
    jmp cond_end_6(%t21)
cond_e_5:
    %t22 = load.i64 %loc_1, align 8
    %t23 = trunc.i32 %t22
    jmp cond_end_6(%t23)
cond_end_6 (%t24: i32):
    jmp cond_end_3(%t24)
cond_end_3 (%t25: i32):
    ret %t25
.endproc

.proc export @__fixsfsi (%p_0: i32) : i32, cc "c"
entry:
    %loc_0 = alloca i32, align 4
    store.i32 %p_0, %loc_0, align 4
    %loc_1 = alloca i64, align 8
    %loc_2 = alloca i8, align 1
    %t0 = const.i8 0
    store.i8 %t0, %loc_2, align 1
    %t1 = load.i32 %loc_0, align 4
    %t2 = const.i32 2147483647
    %t3 = and.i32 %t1, %t2
    %t4 = const.i32 2139095040
    %t5 = cmp_gt_u.i32 %t3, %t4
    %t6 = zext.i32 %t5
    %t7 = cmp_ne.i32 %t6, 0
    br %t7, if_t_0, if_end_0
if_t_0:
    %t8 = const.i32 0
    ret %t8
if_end_0:
    %t9 = load.i32 %loc_0, align 4
    %t10 = ptr_add.i64 %loc_2, 0
    %t11 = call @sf_to_u64_trunc(%t9, %t10)
    store.i64 %t11, %loc_1, align 8
    %t12 = load.i8 %loc_2, align 1
    %t13 = cmp_ne.i8 %t12, 0
    %t14 = cmp_ne.i8 %t13, 0
    br %t14, if_t_1, if_end_1
if_t_1:
    %t15 = load.i64 %loc_1, align 8
    %t16 = const.i64 2147483648
    %t17 = cmp_ge_u.i64 %t15, %t16
    %t18 = zext.i32 %t17
    %t19 = cmp_ne.i32 %t18, 0
    br %t19, cond_t_2, cond_e_3
cond_t_2:
    %t20 = const.i32 2147483647
    %t21 = sub.i32 0, %t20
    %t22 = const.i32 1
    %t23 = sub.i32 %t21, %t22
    jmp cond_end_4(%t23)
cond_e_3:
    %t24 = const.i32 0
    %t25 = load.i64 %loc_1, align 8
    %t26 = trunc.i32 %t25
    %t27 = sub.i32 %t24, %t26
    jmp cond_end_4(%t27)
cond_end_4 (%t28: i32):
    ret %t28
if_end_1:
    %t29 = load.i64 %loc_1, align 8
    %t30 = const.i64 2147483647
    %t31 = cmp_ge_u.i64 %t29, %t30
    %t32 = zext.i32 %t31
    %t33 = cmp_ne.i32 %t32, 0
    br %t33, cond_t_5, cond_e_6
cond_t_5:
    %t34 = const.i32 2147483647
    jmp cond_end_7(%t34)
cond_e_6:
    %t35 = load.i64 %loc_1, align 8
    %t36 = trunc.i32 %t35
    jmp cond_end_7(%t36)
cond_end_7 (%t37: i32):
    ret %t37
.endproc

.proc export @__fixunsdfsi (%p_0: i64) : i32, cc "c"
entry:
    %loc_0 = alloca i64, align 8
    store.i64 %p_0, %loc_0, align 8
    %loc_1 = alloca i64, align 8
    %loc_2 = alloca i8, align 1
    %t0 = const.i8 0
    store.i8 %t0, %loc_2, align 1
    %t1 = load.i64 %loc_0, align 8
    %t2 = const.i64 9223372036854775807
    %t3 = and.i64 %t1, %t2
    %t4 = const.i64 9218868437227405312
    %t5 = cmp_gt_u.i64 %t3, %t4
    %t6 = zext.i32 %t5
    %t7 = cmp_ne.i32 %t6, 0
    br %t7, if_t_0, if_end_0
if_t_0:
    %t8 = const.i32 0
    ret %t8
if_end_0:
    %t9 = load.i64 %loc_0, align 8
    %t10 = ptr_add.i64 %loc_2, 0
    %t11 = call @df_to_u64_trunc(%t9, %t10)
    store.i64 %t11, %loc_1, align 8
    %t12 = load.i8 %loc_2, align 1
    %t13 = cmp_ne.i8 %t12, 0
    %t14 = cmp_ne.i8 %t13, 0
    br %t14, cond_t_1, cond_e_2
cond_t_1:
    %t15 = const.i32 0
    jmp cond_end_3(%t15)
cond_e_2:
    %t16 = load.i64 %loc_1, align 8
    %t17 = const.i64 4294967295
    %t18 = cmp_gt_u.i64 %t16, %t17
    %t19 = zext.i32 %t18
    %t20 = cmp_ne.i32 %t19, 0
    br %t20, cond_t_4, cond_e_5
cond_t_4:
    %t21 = const.i32 4294967295
    jmp cond_end_6(%t21)
cond_e_5:
    %t22 = load.i64 %loc_1, align 8
    %t23 = trunc.i32 %t22
    jmp cond_end_6(%t23)
cond_end_6 (%t24: i32):
    jmp cond_end_3(%t24)
cond_end_3 (%t25: i32):
    ret %t25
.endproc

.proc export @__fixdfsi (%p_0: i64) : i32, cc "c"
entry:
    %loc_0 = alloca i64, align 8
    store.i64 %p_0, %loc_0, align 8
    %loc_1 = alloca i64, align 8
    %loc_2 = alloca i8, align 1
    %t0 = const.i8 0
    store.i8 %t0, %loc_2, align 1
    %t1 = load.i64 %loc_0, align 8
    %t2 = const.i64 9223372036854775807
    %t3 = and.i64 %t1, %t2
    %t4 = const.i64 9218868437227405312
    %t5 = cmp_gt_u.i64 %t3, %t4
    %t6 = zext.i32 %t5
    %t7 = cmp_ne.i32 %t6, 0
    br %t7, if_t_0, if_end_0
if_t_0:
    %t8 = const.i32 0
    ret %t8
if_end_0:
    %t9 = load.i64 %loc_0, align 8
    %t10 = ptr_add.i64 %loc_2, 0
    %t11 = call @df_to_u64_trunc(%t9, %t10)
    store.i64 %t11, %loc_1, align 8
    %t12 = load.i8 %loc_2, align 1
    %t13 = cmp_ne.i8 %t12, 0
    %t14 = cmp_ne.i8 %t13, 0
    br %t14, if_t_1, if_end_1
if_t_1:
    %t15 = load.i64 %loc_1, align 8
    %t16 = const.i64 2147483648
    %t17 = cmp_ge_u.i64 %t15, %t16
    %t18 = zext.i32 %t17
    %t19 = cmp_ne.i32 %t18, 0
    br %t19, cond_t_2, cond_e_3
cond_t_2:
    %t20 = const.i32 2147483647
    %t21 = sub.i32 0, %t20
    %t22 = const.i32 1
    %t23 = sub.i32 %t21, %t22
    jmp cond_end_4(%t23)
cond_e_3:
    %t24 = const.i32 0
    %t25 = load.i64 %loc_1, align 8
    %t26 = trunc.i32 %t25
    %t27 = sub.i32 %t24, %t26
    jmp cond_end_4(%t27)
cond_end_4 (%t28: i32):
    ret %t28
if_end_1:
    %t29 = load.i64 %loc_1, align 8
    %t30 = const.i64 2147483647
    %t31 = cmp_ge_u.i64 %t29, %t30
    %t32 = zext.i32 %t31
    %t33 = cmp_ne.i32 %t32, 0
    br %t33, cond_t_5, cond_e_6
cond_t_5:
    %t34 = const.i32 2147483647
    jmp cond_end_7(%t34)
cond_e_6:
    %t35 = load.i64 %loc_1, align 8
    %t36 = trunc.i32 %t35
    jmp cond_end_7(%t36)
cond_end_7 (%t37: i32):
    ret %t37
.endproc

.proc export @__fixunssfdi (%p_0: i32) : i64, cc "c"
entry:
    %loc_0 = alloca i32, align 4
    store.i32 %p_0, %loc_0, align 4
    %loc_1 = alloca i64, align 8
    %loc_2 = alloca i8, align 1
    %t0 = const.i8 0
    store.i8 %t0, %loc_2, align 1
    %t1 = load.i32 %loc_0, align 4
    %t2 = const.i32 2147483647
    %t3 = and.i32 %t1, %t2
    %t4 = const.i32 2139095040
    %t5 = cmp_gt_u.i32 %t3, %t4
    %t6 = zext.i32 %t5
    %t7 = cmp_ne.i32 %t6, 0
    br %t7, if_t_0, if_end_0
if_t_0:
    %t8 = const.i64 0
    ret %t8
if_end_0:
    %t9 = load.i32 %loc_0, align 4
    %t10 = ptr_add.i64 %loc_2, 0
    %t11 = call @sf_to_u64_trunc(%t9, %t10)
    store.i64 %t11, %loc_1, align 8
    %t12 = load.i8 %loc_2, align 1
    %t13 = cmp_ne.i8 %t12, 0
    %t14 = cmp_ne.i8 %t13, 0
    br %t14, cond_t_1, cond_e_2
cond_t_1:
    %t15 = const.i64 0
    jmp cond_end_3(%t15)
cond_e_2:
    %t16 = load.i64 %loc_1, align 8
    jmp cond_end_3(%t16)
cond_end_3 (%t17: i64):
    ret %t17
.endproc

.proc export @__fixsfdi (%p_0: i32) : i64, cc "c"
entry:
    %loc_0 = alloca i32, align 4
    store.i32 %p_0, %loc_0, align 4
    %loc_1 = alloca i64, align 8
    %loc_2 = alloca i8, align 1
    %t0 = const.i8 0
    store.i8 %t0, %loc_2, align 1
    %t1 = load.i32 %loc_0, align 4
    %t2 = const.i32 2147483647
    %t3 = and.i32 %t1, %t2
    %t4 = const.i32 2139095040
    %t5 = cmp_gt_u.i32 %t3, %t4
    %t6 = zext.i32 %t5
    %t7 = cmp_ne.i32 %t6, 0
    br %t7, if_t_0, if_end_0
if_t_0:
    %t8 = const.i64 0
    ret %t8
if_end_0:
    %t9 = load.i32 %loc_0, align 4
    %t10 = ptr_add.i64 %loc_2, 0
    %t11 = call @sf_to_u64_trunc(%t9, %t10)
    store.i64 %t11, %loc_1, align 8
    %t12 = load.i8 %loc_2, align 1
    %t13 = cmp_ne.i8 %t12, 0
    %t14 = cmp_ne.i8 %t13, 0
    br %t14, if_t_1, if_end_1
if_t_1:
    %t15 = load.i64 %loc_1, align 8
    %t16 = const.i64 1
    %t17 = const.i32 63
    %t18 = zext.i64 %t17
    %t19 = shl.i64 %t16, %t18
    %t20 = cmp_ge_u.i64 %t15, %t19
    %t21 = zext.i32 %t20
    %t22 = cmp_ne.i32 %t21, 0
    br %t22, cond_t_2, cond_e_3
cond_t_2:
    %t23 = const.i64 9223372036854775807
    %t24 = sub.i64 0, %t23
    %t25 = const.i64 1
    %t26 = sub.i64 %t24, %t25
    jmp cond_end_4(%t26)
cond_e_3:
    %t27 = const.i64 0
    %t28 = load.i64 %loc_1, align 8
    %t29 = sub.i64 %t27, %t28
    jmp cond_end_4(%t29)
cond_end_4 (%t30: i64):
    ret %t30
if_end_1:
    %t31 = load.i64 %loc_1, align 8
    %t32 = const.i64 9223372036854775807
    %t33 = cmp_ge_u.i64 %t31, %t32
    %t34 = zext.i32 %t33
    %t35 = cmp_ne.i32 %t34, 0
    br %t35, cond_t_5, cond_e_6
cond_t_5:
    %t36 = const.i64 9223372036854775807
    jmp cond_end_7(%t36)
cond_e_6:
    %t37 = load.i64 %loc_1, align 8
    jmp cond_end_7(%t37)
cond_end_7 (%t38: i64):
    ret %t38
.endproc

.proc export @__fixunsdfdi (%p_0: i64) : i64, cc "c"
entry:
    %loc_0 = alloca i64, align 8
    store.i64 %p_0, %loc_0, align 8
    %loc_1 = alloca i64, align 8
    %loc_2 = alloca i8, align 1
    %t0 = const.i8 0
    store.i8 %t0, %loc_2, align 1
    %t1 = load.i64 %loc_0, align 8
    %t2 = const.i64 9223372036854775807
    %t3 = and.i64 %t1, %t2
    %t4 = const.i64 9218868437227405312
    %t5 = cmp_gt_u.i64 %t3, %t4
    %t6 = zext.i32 %t5
    %t7 = cmp_ne.i32 %t6, 0
    br %t7, if_t_0, if_end_0
if_t_0:
    %t8 = const.i64 0
    ret %t8
if_end_0:
    %t9 = load.i64 %loc_0, align 8
    %t10 = ptr_add.i64 %loc_2, 0
    %t11 = call @df_to_u64_trunc(%t9, %t10)
    store.i64 %t11, %loc_1, align 8
    %t12 = load.i8 %loc_2, align 1
    %t13 = cmp_ne.i8 %t12, 0
    %t14 = cmp_ne.i8 %t13, 0
    br %t14, cond_t_1, cond_e_2
cond_t_1:
    %t15 = const.i64 0
    jmp cond_end_3(%t15)
cond_e_2:
    %t16 = load.i64 %loc_1, align 8
    jmp cond_end_3(%t16)
cond_end_3 (%t17: i64):
    ret %t17
.endproc

.proc export @__fixdfdi (%p_0: i64) : i64, cc "c"
entry:
    %loc_0 = alloca i64, align 8
    store.i64 %p_0, %loc_0, align 8
    %loc_1 = alloca i64, align 8
    %loc_2 = alloca i8, align 1
    %t0 = const.i8 0
    store.i8 %t0, %loc_2, align 1
    %t1 = load.i64 %loc_0, align 8
    %t2 = const.i64 9223372036854775807
    %t3 = and.i64 %t1, %t2
    %t4 = const.i64 9218868437227405312
    %t5 = cmp_gt_u.i64 %t3, %t4
    %t6 = zext.i32 %t5
    %t7 = cmp_ne.i32 %t6, 0
    br %t7, if_t_0, if_end_0
if_t_0:
    %t8 = const.i64 0
    ret %t8
if_end_0:
    %t9 = load.i64 %loc_0, align 8
    %t10 = ptr_add.i64 %loc_2, 0
    %t11 = call @df_to_u64_trunc(%t9, %t10)
    store.i64 %t11, %loc_1, align 8
    %t12 = load.i8 %loc_2, align 1
    %t13 = cmp_ne.i8 %t12, 0
    %t14 = cmp_ne.i8 %t13, 0
    br %t14, if_t_1, if_end_1
if_t_1:
    %t15 = load.i64 %loc_1, align 8
    %t16 = const.i64 1
    %t17 = const.i32 63
    %t18 = zext.i64 %t17
    %t19 = shl.i64 %t16, %t18
    %t20 = cmp_ge_u.i64 %t15, %t19
    %t21 = zext.i32 %t20
    %t22 = cmp_ne.i32 %t21, 0
    br %t22, cond_t_2, cond_e_3
cond_t_2:
    %t23 = const.i64 9223372036854775807
    %t24 = sub.i64 0, %t23
    %t25 = const.i64 1
    %t26 = sub.i64 %t24, %t25
    jmp cond_end_4(%t26)
cond_e_3:
    %t27 = const.i64 0
    %t28 = load.i64 %loc_1, align 8
    %t29 = sub.i64 %t27, %t28
    jmp cond_end_4(%t29)
cond_end_4 (%t30: i64):
    ret %t30
if_end_1:
    %t31 = load.i64 %loc_1, align 8
    %t32 = const.i64 9223372036854775807
    %t33 = cmp_ge_u.i64 %t31, %t32
    %t34 = zext.i32 %t33
    %t35 = cmp_ne.i32 %t34, 0
    br %t35, cond_t_5, cond_e_6
cond_t_5:
    %t36 = const.i64 9223372036854775807
    jmp cond_end_7(%t36)
cond_e_6:
    %t37 = load.i64 %loc_1, align 8
    jmp cond_end_7(%t37)
cond_end_7 (%t38: i64):
    ret %t38
.endproc
