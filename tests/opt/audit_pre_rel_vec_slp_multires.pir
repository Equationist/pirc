; OPT_LEVEL: -O3
; EXPECT_RET: 0
; EXPECT_LIR_CONTAINS: add.v2i64
; EXPECT_LIR_CONTAINS: store.v2i64
; Regression (B2): slp_vec must populate val_def_pos for ALL results of
; multi-result instructions (such as mul_wide_u.i64 %lo, %hi) so SPLAT/GATHER
; nodes using secondary results are never scheduled before their definition.

.data @in_arr, array(2, i64), align 16
    .i64 10, 20
.enddata
.data @out_arr, array(2, i64), align 16
    .zero
.enddata
.data @out_arr2, array(2, i64), align 16
    .zero
.enddata

.proc @slp_multires_splat (%in: ptr noalias, %out: ptr noalias, %x: i64, %y: i64) : i64, cc "c", nounwind, noinline
entry:
    %a0 = load.i64 %in, align 8
    %in1 = ptr_add.i64 %in, 8
    %a1 = load.i64 %in1, align 8
    %lo, %hi = mul_wide_u.i64 %x, %y
    %s0 = add.i64 %a0, %hi
    %s1 = add.i64 %a1, %hi
    store.i64 %s0, %out, align 8
    %out1 = ptr_add.i64 %out, 8
    store.i64 %s1, %out1, align 8
    ret %lo
.endproc

.proc @slp_multires_gather (%in: ptr noalias, %out: ptr noalias, %x: i64, %y: i64) : void, cc "c", nounwind, noinline
entry:
    %a0 = load.i64 %in, align 8
    %in1 = ptr_add.i64 %in, 8
    %a1 = load.i64 %in1, align 8
    %b0 = add.i64 %a0, 3
    %b1 = add.i64 %a1, 3
    %lo, %hi = mul_wide_u.i64 %x, %y
    %c0 = xor.i64 %b0, %hi
    %c1 = xor.i64 %b1, %lo
    %d0 = add.i64 %c0, %a0
    %d1 = add.i64 %c1, %a1
    store.i64 %d0, %out, align 8
    %out1 = ptr_add.i64 %out, 8
    store.i64 %d1, %out1, align 8
    ret
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %pin  = addr @in_arr
    %pout = addr @out_arr
    %pout2 = addr @out_arr2
    ; x = 2^32, y = 5 * 2^32 + 3 => hi = 5, lo = 3 * 2^32 = 12884901888
    %lo = call @slp_multires_splat(%pin, %pout, 4294967296, 21474836483)
    %r0 = load.i64 %pout, align 8
    %pout_1 = ptr_add.i64 %pout, 8
    %r1 = load.i64 %pout_1, align 8
    %ok0 = cmp_eq.i64 %lo, 12884901888
    %ok1 = cmp_eq.i64 %r0, 15
    %ok2 = cmp_eq.i64 %r1, 25

    ; x = 2^32, y = 7 * 2^32 + 0 => hi = 7, lo = 0
    ; b = [13, 23], c = [13^7=10, 23^0=23], d = [10+10=20, 23+20=43]
    call @slp_multires_gather(%pin, %pout2, 4294967296, 30064771072)
    %g0 = load.i64 %pout2, align 8
    %pout2_1 = ptr_add.i64 %pout2, 8
    %g1 = load.i64 %pout2_1, align 8
    %ok3 = cmp_eq.i64 %g0, 20
    %ok4 = cmp_eq.i64 %g1, 43

    %a = and.i8 %ok0, %ok1
    %b = and.i8 %ok2, %ok3
    %c = and.i8 %a, %b
    %all = and.i8 %c, %ok4
    %retv = select.i32 %all, 0, 1
    ret %retv
.endproc
