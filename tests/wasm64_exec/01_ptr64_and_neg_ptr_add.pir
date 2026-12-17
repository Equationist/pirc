; WASM64 smoke test: 64-bit pointer size, negative i32 ptr_add sign-extension,
; 64-bit global pointer tables, alloca_dyn, stacksave/stackrestore.
.target "wasm64-unknown-unknown"

.type @TwoPtrs, struct
    .field ptr
    .field ptr
.endtype

.data @g_arr, align 4
    .i32 10
    .i32 20
    .i32 30
    .i32 40
.enddata

.rodata @g_ptr_table, align 8
    .ptr @g_arr
    .ptr @g_arr + 12
.enddata

.proc @test_neg_ptr_add (%end_p: ptr, %neg_off: i32) : i32, noinline
entry:
    %p = ptr_add.i32 %end_p, %neg_off
    %v = load.i32 %p, align 4
    ret %v
.endproc

.proc @test_alloca_dyn (%n: i32) : i32, noinline
entry:
    %sp0 = stacksave
    %buf = alloca_dyn %n, align 16
    store.i32 77, %buf, align 4
    %p1 = ptr_add.i32 %buf, 4
    store.i32 23, %p1, align 4
    %a = load.i32 %buf, align 4
    %b = load.i32 %p1, align 4
    stackrestore %sp0
    %sum = add.i32 %a, %b
    ret %sum
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    ; 1. Verify pointer size is 8 bytes via @TwoPtrs field offset
    %tp = alloca @TwoPtrs
    %f0 = field_ptr @TwoPtrs, %tp, 0
    %f1 = field_ptr @TwoPtrs, %tp, 1
    %i0 = ptrtoint.i64 %f0
    %i1 = ptrtoint.i64 %f1
    %psz = sub.i64 %i1, %i0
    %ok_psz = cmp_eq.i64 %psz, 8
    br %ok_psz, chk_tbl, fail

chk_tbl:
    ; 2. Verify 64-bit global pointer table entries (8-byte LE relocs)
    %tbl = addr @g_ptr_table
    %p_first = load.ptr %tbl, align 8
    %tbl1 = ptr_add.i32 %tbl, 8
    %p_last = load.ptr %tbl1, align 8
    %v_first = load.i32 %p_first, align 4
    %v_last = load.i32 %p_last, align 4
    ; Negative i32 offset (-8) from @g_arr+12 must sign-extend to -8 -> @g_arr+4 == 20
    %neg8 = const.i32 -8
    %v_mid = call @test_neg_ptr_add(%p_last, %neg8)
    %s1 = add.i32 %v_first, %v_last
    %s2 = add.i32 %s1, %v_mid
    ; 10 + 40 + 20 = 70
    %ok_tbl = cmp_eq.i32 %s2, 70
    br %ok_tbl, chk_dyn, fail

chk_dyn:
    ; 3. Verify alloca_dyn with i32 size zero-extended to i64 + stacksave/stackrestore
    %d = call @test_alloca_dyn(32)
    %ok_dyn = cmp_eq.i32 %d, 100
    br %ok_dyn, ok, fail

ok:
    ret 0
fail:
    ret 1
.endproc
