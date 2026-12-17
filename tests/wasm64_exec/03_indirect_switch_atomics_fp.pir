; WASM64 smoke test: call_indirect (table32), dense switch jump table (i64 addr),
; 64-bit atomics (ptr_loc / old_loc non-aliasing), and f32/f64 arithmetic.
.target "wasm64-unknown-unknown"

.sig @BinOp (i32, i32) : i32, cc "c"

.data @g_atom64, i64, align 8
    .i64 1000
.enddata

.proc @op_add (%a: i32, %b: i32) : i32, cc "c", noinline
entry:
    %r = add.i32 %a, %b
    ret %r
.endproc

.proc @op_mul (%a: i32, %b: i32) : i32, cc "c", noinline
entry:
    %r = mul.i32 %a, %b
    ret %r
.endproc

.rodata @fn_table, align 8
    .ptr @op_add
    .ptr @op_mul
.enddata

.proc @dense_sw (%k: i32) : i32, noinline
entry:
    switch.i32 %k, def
        .case 0, c0
        .case 1, c1
        .case 2, c2
        .case 3, c3
        .case 4, c4
        .case 5, c5
    .endswitch
c0:
    ret 11
c1:
    ret 22
c2:
    ret 33
c3:
    ret 44
c4:
    ret 55
c5:
    ret 66
def:
    ret 99
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    ; 1. Indirect calls via 64-bit global table
    %ft = addr @fn_table
    %f0 = load.ptr %ft, align 8
    %ft1 = ptr_add.i32 %ft, 8
    %f1 = load.ptr %ft1, align 8
    %r0 = call_indirect @BinOp, %f0(15, 27)
    %r1 = call_indirect @BinOp, %f1(6, 7)
    %ok_ind = cmp_eq.i32 %r0, 42
    %ok_ind2 = cmp_eq.i32 %r1, 42
    %ok_a = and.i8 %ok_ind, %ok_ind2
    br %ok_a, chk_sw, fail

chk_sw:
    ; 2. Dense switch table (i64 address math)
    %s0 = call @dense_sw(0)
    %s3 = call @dense_sw(3)
    %s5 = call @dense_sw(5)
    %sd = call @dense_sw(99)
    %ss1 = add.i32 %s0, %s3
    %ss2 = add.i32 %s5, %sd
    %ss = add.i32 %ss1, %ss2
    ; 11 + 44 + 66 + 99 = 220
    %ok_sw = cmp_eq.i32 %ss, 220
    br %ok_sw, chk_atom, fail

chk_atom:
    ; 3. 64-bit atomic_rmw & atomic_cmpxchg (must not alias ptr_loc & old_loc)
    %ap = addr @g_atom64
    %old_add = atomic_rmw.add.i64 %ap, 234 [seq_cst]
    %cur1 = atomic_load.i64 %ap [seq_cst]
    %old_cas, %ok_cas = atomic_cmpxchg.i64 %ap, 1234, 5678 [acq_rel, acquire]
    %cur2 = atomic_load.i64 %ap [seq_cst]
    %c1 = cmp_eq.i64 %old_add, 1000
    %c2 = cmp_eq.i64 %cur1, 1234
    %c3 = cmp_eq.i64 %old_cas, 1234
    %c4 = cmp_eq.i64 %cur2, 5678
    %ca = and.i8 %c1, %c2
    %cb = and.i8 %c3, %c4
    %cc = and.i8 %ca, %cb
    %cd = and.i8 %cc, %ok_cas
    br %cd, chk_fp, fail

chk_fp:
    ; 4. f32 & f64 math
    %x = const.f64 9.0
    %sx = fsqrt.f64 %x
    %nx = fneg.f64 %sx
    %ax = fabs.f64 %nx
    %iv = fptosi.i32 %ax
    %ok_fp = cmp_eq.i32 %iv, 3
    br %ok_fp, ok, fail

ok:
    ret 0
fail:
    ret 1
.endproc
