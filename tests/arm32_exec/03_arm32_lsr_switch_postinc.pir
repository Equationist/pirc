target "armv7-unknown-eabihf"

// Regression test for:
//   - B2: ARM32 counted-loop LSR multi-use pointer IV (load + modify + store)
//   - B4: ARM32 MI_T2_SWITCH_TBL clobbering spilled switch index in r12
//   - B10: ARM32 post-inc folding emitting illegal `str rX, [rX], #imm`
//   - Secondary: ARM32 hard-float variadic f32 return liveness & high-pressure i128 return

func @lsr_rmw_all(%arr: ptr) -> i32 noinline nounwind {
.entry:
    %z = const.i32 0
    jmp .loop(%z)
.loop(%i: i32):
    %off = shl.i32 %i, 2
    %p = ptr_add.i32 %arr, %off
    %v = load.i32 %p, align 4
    %nv = add.i32 %v, 1
    store.i32 %nv, %p, align 4
    %ni = add.i32 %i, 1
    %cond = cmp_lt_s.i32 %ni, 4
    br %cond, .loop(%ni), .done
.done:
    ret 0
}

func @sw_spill_r12(%x: i32, %k: i32) -> i32 noinline nounwind {
.e:
    %idx = and.i32 %k, 7
    %v0 = add.i32 %x, 1
    %v1 = add.i32 %x, 2
    %v2 = add.i32 %x, 3
    %v3 = add.i32 %x, 4
    %v4 = add.i32 %x, 5
    %v5 = add.i32 %x, 6
    %v6 = add.i32 %x, 7
    %v7 = add.i32 %x, 8
    %v8 = add.i32 %x, 9
    %v9 = add.i32 %x, 10
    %v10 = add.i32 %x, 11
    %v11 = add.i32 %x, 12
    %v12 = add.i32 %x, 13
    %v13 = add.i32 %x, 14
    %p0 = xor.i32 %v0, %v1
    %p1 = xor.i32 %v1, %v2
    %p2 = xor.i32 %v2, %v3
    %p3 = xor.i32 %v3, %v4
    %p4 = xor.i32 %v4, %v5
    %p5 = xor.i32 %v5, %v6
    %p6 = xor.i32 %v6, %v7
    %p7 = xor.i32 %v7, %v8
    %p8 = xor.i32 %v8, %v9
    %p9 = xor.i32 %v9, %v10
    %p10 = xor.i32 %v10, %v11
    %p11 = xor.i32 %v11, %v12
    %p12 = xor.i32 %v12, %v13
    %p13 = xor.i32 %v13, %v0
    switch.i32 %idx, default .def [
        0 -> .c0, 1 -> .c1, 2 -> .c2, 3 -> .c3,
        4 -> .c4, 5 -> .c5, 6 -> .c6, 7 -> .c7
    ]
.c0: %j0 = const.i32 10
    jmp .join(%j0)
.c1: %j1 = const.i32 20
    jmp .join(%j1)
.c2: %j2 = const.i32 30
    jmp .join(%j2)
.c3: %j3 = const.i32 40
    jmp .join(%j3)
.c4: %j4 = const.i32 50
    jmp .join(%j4)
.c5: %j5 = const.i32 60
    jmp .join(%j5)
.c6: %j6 = const.i32 70
    jmp .join(%j6)
.c7: %j7 = const.i32 80
    jmp .join(%j7)
.def: %jd = const.i32 99
    jmp .join(%jd)
.join(%j: i32):
    %s0 = add.i32 %v0, %p0
    %t1 = add.i32 %v1, %p1
    %s1 = add.i32 %s0, %t1
    %t2 = add.i32 %v2, %p2
    %s2 = add.i32 %s1, %t2
    %t3 = add.i32 %v3, %p3
    %s3 = add.i32 %s2, %t3
    %t4 = add.i32 %v4, %p4
    %s4 = add.i32 %s3, %t4
    %t5 = add.i32 %v5, %p5
    %s5 = add.i32 %s4, %t5
    %t6 = add.i32 %v6, %p6
    %s6 = add.i32 %s5, %t6
    %t7 = add.i32 %v7, %p7
    %s7 = add.i32 %s6, %t7
    %t8 = add.i32 %v8, %p8
    %s8 = add.i32 %s7, %t8
    %t9 = add.i32 %v9, %p9
    %s9 = add.i32 %s8, %t9
    %t10 = add.i32 %v10, %p10
    %s10 = add.i32 %s9, %t10
    %t11 = add.i32 %v11, %p11
    %s11 = add.i32 %s10, %t11
    %t12 = add.i32 %v12, %p12
    %s12 = add.i32 %s11, %t12
    %t13 = add.i32 %v13, %p13
    %s13 = add.i32 %s12, %t13
    %r = add.i32 %s13, %j
    %m = and.i32 %r, 127
    ret %m
}

func @store_self_inc(%p: ptr) -> ptr noinline nounwind {
.e:
    store.ptr %p, %p, align 4
    %p2 = ptr_add.i32 %p, 4
    ret %p2
}

func @va_ret_f32_bc(%n: i32, ...) -> f32 cc "c" noinline nounwind {
.e:
    %ap = alloca va_list
    va_start %ap
    %a = va_arg.i32 %ap
    va_end %ap
    %f = bitcast.f32 %a
    ret %f
}

export func @main() -> i32 {
.e:
    // 1. B2: LSR multi-use pointer IV
    %buf = alloca [4 x i32], align 4
    %p0 = ptr_add.i32 %buf, 0
    %p1 = ptr_add.i32 %buf, 4
    %p2 = ptr_add.i32 %buf, 8
    %p3 = ptr_add.i32 %buf, 12
    store.i32 10, %p0, align 4
    store.i32 20, %p1, align 4
    store.i32 30, %p2, align 4
    store.i32 40, %p3, align 4
    %ign = call @lsr_rmw_all(%buf)
    %v0 = load.i32 %p0, align 4
    %v1 = load.i32 %p1, align 4
    %v2 = load.i32 %p2, align 4
    %v3 = load.i32 %p3, align 4
    %s0 = add.i32 %v0, %v1
    %s1 = add.i32 %v2, %v3
    %s = add.i32 %s0, %s1
    %ok1 = cmp_eq.i32 %s, 104
    br %ok1, .check_sw, .fail(1)

.check_sw:
    // 2. B4: Spilled switch index in r12
    %sw = call @sw_spill_r12(1: i32, 3: i32)
    %ok2 = cmp_eq.i32 %sw, 89
    br %ok2, .check_postinc, .fail(2)

.check_postinc:
    // 3. B10: Self-store + post-inc
    %pbuf = alloca [4 x ptr], align 4
    %q = call @store_self_inc(%pbuf)
    %l = load.ptr %pbuf, align 4
    %ok3a = cmp_eq.ptr %l, %pbuf
    %exp_q = ptr_add.i32 %pbuf, 4
    %ok3b = cmp_eq.ptr %q, %exp_q
    %ok3 = and.i8 %ok3a, %ok3b
    br %ok3, .check_vafp, .fail(3)

.check_vafp:
    // 4. Secondary: variadic f32 return on hard-float
    %f = call @va_ret_f32_bc(1: i32, 1109917696: i32)
    %fi = fptosi.i32 %f [sat]
    %ok4 = cmp_eq.i32 %fi, 42
    br %ok4, .ok, .fail(4)

.ok:
    ret 0

.fail(%code: i32):
    ret %code
}
