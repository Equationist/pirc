target "armv7-unknown-eabihf"

// Regression test for ARM32 / Thumb-2 Pass 2c dead-PTR_ADD & shared-SHL fusion bug:
// 1) GVN-deduplicated duplicate ptr_add(base, shl(idx, 1)) feeding halfword load/store
//    leaves a dead ptr_add in fn->insts.data; raw iteration over fn->insts.data must NOT
//    inflate shl_folded[] and suppress the live shl needed by ldrh/strh (which lack shifted
//    register indices on ARM32).
// 2) Shared shl(j, 1) feeding both a halfword load ptr_add(a, off) and a non-suppressed
//    ptr_add(ptr_add(a, off), 2) for insertion-sort shift must keep the live shl when any
//    live consumer cannot fold the shift.

@hist_data = global [8 x i16] = { 17, 35, 52, 19, 101, 44, 67, 83 }, align 2
@sort_init = global [8 x i16] = { 42, -7, 19, 0, -100, 327, 19, -1 }, align 2

func @test_dead_ptr_add_hist(%arr: ptr, %n: i32, %div: i32, %hist: ptr) -> i32 nounwind {
.entry:
    %sum_slot = alloca i32, align 4
    %i_slot   = alloca i32, align 4
    store.i32 0, %sum_slot, align 4
    store.i32 0, %i_slot, align 4
    jmp .loop

.loop:
    %i = load.i32 %i_slot, align 4
    %cond = cmp_lt_s.i32 %i, %n
    br %cond, .body, .done

.body:
    %aoff = shl.i32 %i, 1 [mask]
    %aptr = ptr_add.i32 %arr, %aoff
    %v16  = load.i16 %aptr, align 2
    %v    = zext.i32 %v16
    %q    = div_s.i32 %v, %div [unsafe]
    %r    = rem_s.i32 %v, %div [unsafe]
    %cur  = load.i32 %sum_slot, align 4
    %nsum = add.i32 %cur, %q [wrap]
    store.i32 %nsum, %sum_slot, align 4

    // Duplicate ptr_add(hist, shl(r & 7, 1)) so GVN eliminates the second one,
    // leaving a dead PTR_ADD in fn->insts.data referencing the same SHL value.
    %b0   = and.i32 %r, 7
    %off0 = shl.i32 %b0, 1 [mask]
    %p_st = ptr_add.i32 %hist, %off0
    %b1   = and.i32 %r, 7
    %off1 = shl.i32 %b1, 1 [mask]
    %p_ld = ptr_add.i32 %hist, %off1
    %hv16 = load.i16 %p_ld, align 2
    %hv   = zext.i32 %hv16
    %hv1  = add.i32 %hv, 1 [wrap]
    %hv1t = trunc.i16 %hv1
    store.i16 %hv1t, %p_st, align 2

    %ni = add.i32 %i, 1 [wrap]
    store.i32 %ni, %i_slot, align 4
    jmp .loop

.done:
    %res = load.i32 %sum_slot, align 4
    ret %res
}

func @test_isort_shared_shl(%a: ptr, %n: i32) -> i32 nounwind {
.entry:
    %i_slot = alloca i32, align 4
    %j_slot = alloca i32, align 4
    %key_slot = alloca i16, align 2
    store.i32 1, %i_slot, align 4
    jmp .outer

.outer:
    %i = load.i32 %i_slot, align 4
    %oc = cmp_lt_s.i32 %i, %n
    br %oc, .outer_body, .outer_done

.outer_body:
    %ioff = shl.i32 %i, 1 [mask]
    %iptr = ptr_add.i32 %a, %ioff
    %key  = load.i16 %iptr, align 2
    store.i16 %key, %key_slot, align 2
    %j0 = sub.i32 %i, 1 [wrap]
    store.i32 %j0, %j_slot, align 4
    jmp .inner

.inner:
    %j = load.i32 %j_slot, align 4
    %jge = cmp_ge_s.i32 %j, 0
    br %jge, .inner_cmp, .inner_done

.inner_cmp:
    %joff = shl.i32 %j, 1 [mask]
    %jptr = ptr_add.i32 %a, %joff
    %aj16 = load.i16 %jptr, align 2
    %aj   = sext.i32 %aj16
    %k16  = load.i16 %key_slot, align 2
    %k32  = sext.i32 %k16
    %gt   = cmp_gt_s.i32 %aj, %k32
    br %gt, .inner_shift, .inner_done

.inner_shift:
    // Reuse same shl(j, 1) in ptr_add(a, shl(j, 1)) + 2 for store.i16
    %joff2 = shl.i32 %j, 1 [mask]
    %jptr2 = ptr_add.i32 %a, %joff2
    %dst   = ptr_add.i32 %jptr2, 2
    store.i16 %aj16, %dst, align 2
    %jn = sub.i32 %j, 1 [wrap]
    store.i32 %jn, %j_slot, align 4
    jmp .inner

.inner_done:
    %jf = load.i32 %j_slot, align 4
    %jfoff = shl.i32 %jf, 1 [mask]
    %jfptr = ptr_add.i32 %a, %jfoff
    %ins   = ptr_add.i32 %jfptr, 2
    %kf    = load.i16 %key_slot, align 2
    store.i16 %kf, %ins, align 2
    %inext = add.i32 %i, 1 [wrap]
    store.i32 %inext, %i_slot, align 4
    jmp .outer

.outer_done:
    // Weighted checksum of sorted array
    %acc_slot = alloca i32, align 4
    store.i32 0, %acc_slot, align 4
    store.i32 0, %i_slot, align 4
    jmp .chk

.chk:
    %ci = load.i32 %i_slot, align 4
    %cc = cmp_lt_s.i32 %ci, %n
    br %cc, .chk_body, .chk_done

.chk_body:
    %coff = shl.i32 %ci, 1 [mask]
    %cptr = ptr_add.i32 %a, %coff
    %cv16 = load.i16 %cptr, align 2
    %cv   = sext.i32 %cv16
    %w    = add.i32 %ci, 1 [wrap]
    %prod = mul.i32 %cv, %w [wrap]
    %ca   = load.i32 %acc_slot, align 4
    %na   = add.i32 %ca, %prod [wrap]
    store.i32 %na, %acc_slot, align 4
    %nci  = add.i32 %ci, 1 [wrap]
    store.i32 %nci, %i_slot, align 4
    jmp .chk

.chk_done:
    %out = load.i32 %acc_slot, align 4
    ret %out
}

export func @main() -> i32 cc "c" nounwind {
.entry:
    %hist = alloca [8 x i16], align 2
    %buf  = alloca [8 x i16], align 2
    %src_h = addr @hist_data
    %src_s = addr @sort_init
    %i_slot = alloca i32, align 4
    store.i32 0, %i_slot, align 4
    jmp .init

.init:
    %i = load.i32 %i_slot, align 4
    %c = cmp_lt_s.i32 %i, 8
    br %c, .init_body, .run

.init_body:
    %off = shl.i32 %i, 1 [mask]
    %hp  = ptr_add.i32 %hist, %off
    store.i16 0, %hp, align 2
    %sp  = ptr_add.i32 %src_s, %off
    %sv  = load.i16 %sp, align 2
    %bp  = ptr_add.i32 %buf, %off
    store.i16 %sv, %bp, align 2
    %ni  = add.i32 %i, 1 [wrap]
    store.i32 %ni, %i_slot, align 4
    jmp .init

.run:
    %r0 = call @test_dead_ptr_add_hist(%src_h, 8, 7, %hist)
    // Fold histogram buckets into checksum
    %h0 = load.i16 %hist, align 2
    %h0z = zext.i32 %h0
    %hp3 = ptr_add.i32 %hist, 6
    %h3 = load.i16 %hp3, align 2
    %h3z = zext.i32 %h3
    %hp6 = ptr_add.i32 %hist, 12
    %h6 = load.i16 %hp6, align 2
    %h6z = zext.i32 %h6
    %r1 = call @test_isort_shared_shl(%buf, 8)
    %t0 = add.i32 %r0, %r1 [wrap]
    %t1 = add.i32 %t0, %h0z [wrap]
    %t2 = add.i32 %t1, %h3z [wrap]
    %t3 = add.i32 %t2, %h6z [wrap]
    %rc = and.i32 %t3, 127
    ret %rc
}
