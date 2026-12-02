// MODE: HIR
// EXPECT_RET: 0
// TEST_SIMD_CAPS: 256
// Regression for R2-L2 & R2-L3: oversized vector undef operands across all SIMD ops,
// calls, returns, branch targets, casts, bitcasts, and memory ops.

func @take_undef(%u: v8i32, %d: v8i32) -> i32 noinline nounwind {
.entry:
    %e = extract.v8i32 %d, 5
    ret %e
}

func @ret_undef() -> v8i32 noinline nounwind {
.entry:
    ret undef
}

func @jmp_undef_helper(%flag: i8, %v: v8i32) -> i32 noinline nounwind {
.entry:
    br %flag, .bb_t, .bb_f

.bb_t:
    jmp .join(undef, 19)

.bb_f:
    jmp .join(%v, 0)

.join(%jv_u: v8i32, %jv_v: i32):
    ret %jv_v
}

export func @main() -> i32 cc "c" nounwind {
.entry:
    // extract / insert / shuffle with undef v4i32 and v8i32
    %u4e = extract.v4i32 undef, 0
    %u8e = extract.v8i32 undef, 0
    %ins = insert.v8i32 undef, 42, 5
    %got_ins = extract.v8i32 %ins, 5

    %def8 = splat.v8i32 7
    %def8b = insert.v8i32 %def8, 19, 5
    %shuf = shuffle.v8i32 %def8b, undef [0, 1, 2, 3, 4, 5, 6, 7]
    %got_shuf = extract.v8i32 %shuf, 5

    // store undef into scratch buffer (never read back)
    %buf = alloca.ptr 32, align 32
    store.v8i32 undef, %buf, align 32

    // select, cmp, fcmp, generic add, splat/bitcast/casts with undef
    %all1 = splat.v8i32 -1
    %sel  = select.v8i32 %all1, %def8b, undef
    %got_sel = extract.v8i32 %sel, 5
    %ucmp = cmp_eq.v8i32 undef, %def8b
    %ufc  = fcmp_oeq.v8f32 undef, undef
    %uadd = add.v8i32 undef, %def8b
    %uspl = splat.v8i32 undef
    %ubc  = bitcast.v8f32 %uspl
    %ucv1 = sitofp.v8f32 %uspl
    %u16  = splat.v8i16 undef
    %ucv2 = sext.v8i32 %u16

    // call & ret with undef oversized vector
    %c1 = call @take_undef(undef, %def8b)
    %c2 = call @ret_undef()

    // jmp passing undef oversized vector block arg
    %cond = cmp_eq.i32 %got_ins, 42
    %jv_v = call @jmp_undef_helper(%cond, %def8b)

    %ok0 = cmp_eq.i32 %got_ins, 42
    %ok1 = cmp_eq.i32 %got_shuf, 19
    %ok2 = cmp_eq.i32 %got_sel, 19
    %ok3 = cmp_eq.i32 %c1, 19
    %ok4 = cmp_eq.i32 %jv_v, 19
    %a0  = and.i8 %ok0, %ok1
    %a1  = and.i8 %ok2, %ok3
    %a2  = and.i8 %a0, %a1
    %ok  = and.i8 %a2, %ok4
    %r   = select.i32 %ok, 0, 1
    ret %r
}
