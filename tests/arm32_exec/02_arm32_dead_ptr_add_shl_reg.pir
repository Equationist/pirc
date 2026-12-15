.target "armv7-unknown-eabihf"

.data @hist_data, array(8, i16), align 2
    .i16 17, 35, 52, 19, 101, 44, 67, 83
.enddata
.data @sort_init, array(8, i16), align 2
    .i16 42, -7, 19, 0, -100, 327, 19, -1
.enddata

.proc @test_dead_ptr_add_hist (%arr: ptr, %n: i32, %div: i32, %hist: ptr) : i32, nounwind
entry:
    %sum_slot = alloca i32, align 4
    %i_slot = alloca i32, align 4
    store.i32 0, %sum_slot, align 4
    store.i32 0, %i_slot, align 4
    jmp loop
loop:
    %i = load.i32 %i_slot, align 4
    %cond = cmp_lt_s.i32 %i, %n
    br %cond, body, done
body:
    %aoff = shl.i32 %i, 1
    %aptr = ptr_add.i32 %arr, %aoff
    %v16 = load.i16 %aptr, align 2
    %v = zext.i32 %v16
    %q = div_s.i32 %v, %div [unsafe]
    %r = rem_s.i32 %v, %div [unsafe]
    %cur = load.i32 %sum_slot, align 4
    %nsum = add.i32 %cur, %q
    store.i32 %nsum, %sum_slot, align 4
    %b0 = and.i32 %r, 7
    %off0 = shl.i32 %b0, 1
    %p_st = ptr_add.i32 %hist, %off0
    %b1 = and.i32 %r, 7
    %off1 = shl.i32 %b1, 1
    %p_ld = ptr_add.i32 %hist, %off1
    %hv16 = load.i16 %p_ld, align 2
    %hv = zext.i32 %hv16
    %hv1 = add.i32 %hv, 1
    %hv1t = trunc.i16 %hv1
    store.i16 %hv1t, %p_st, align 2
    %ni = add.i32 %i, 1
    store.i32 %ni, %i_slot, align 4
    jmp loop
done:
    %res = load.i32 %sum_slot, align 4
    ret %res
.endproc

.proc @test_isort_shared_shl (%a: ptr, %n: i32) : i32, nounwind
entry:
    %i_slot = alloca i32, align 4
    %j_slot = alloca i32, align 4
    %key_slot = alloca i16, align 2
    store.i32 1, %i_slot, align 4
    jmp outer
outer:
    %i = load.i32 %i_slot, align 4
    %oc = cmp_lt_s.i32 %i, %n
    br %oc, outer_body, outer_done
outer_body:
    %ioff = shl.i32 %i, 1
    %iptr = ptr_add.i32 %a, %ioff
    %key = load.i16 %iptr, align 2
    store.i16 %key, %key_slot, align 2
    %j0 = sub.i32 %i, 1
    store.i32 %j0, %j_slot, align 4
    jmp inner
inner:
    %j = load.i32 %j_slot, align 4
    %jge = cmp_ge_s.i32 %j, 0
    br %jge, inner_cmp, inner_done
inner_cmp:
    %joff = shl.i32 %j, 1
    %jptr = ptr_add.i32 %a, %joff
    %aj16 = load.i16 %jptr, align 2
    %aj = sext.i32 %aj16
    %k16 = load.i16 %key_slot, align 2
    %k32 = sext.i32 %k16
    %gt = cmp_gt_s.i32 %aj, %k32
    br %gt, inner_shift, inner_done
inner_shift:
    %joff2 = shl.i32 %j, 1
    %jptr2 = ptr_add.i32 %a, %joff2
    %dst = ptr_add.i32 %jptr2, 2
    store.i16 %aj16, %dst, align 2
    %jn = sub.i32 %j, 1
    store.i32 %jn, %j_slot, align 4
    jmp inner
inner_done:
    %jf = load.i32 %j_slot, align 4
    %jfoff = shl.i32 %jf, 1
    %jfptr = ptr_add.i32 %a, %jfoff
    %ins = ptr_add.i32 %jfptr, 2
    %kf = load.i16 %key_slot, align 2
    store.i16 %kf, %ins, align 2
    %inext = add.i32 %i, 1
    store.i32 %inext, %i_slot, align 4
    jmp outer
outer_done:
    %acc_slot = alloca i32, align 4
    store.i32 0, %acc_slot, align 4
    store.i32 0, %i_slot, align 4
    jmp chk
chk:
    %ci = load.i32 %i_slot, align 4
    %cc = cmp_lt_s.i32 %ci, %n
    br %cc, chk_body, chk_done
chk_body:
    %coff = shl.i32 %ci, 1
    %cptr = ptr_add.i32 %a, %coff
    %cv16 = load.i16 %cptr, align 2
    %cv = sext.i32 %cv16
    %w = add.i32 %ci, 1
    %prod = mul.i32 %cv, %w
    %ca = load.i32 %acc_slot, align 4
    %na = add.i32 %ca, %prod
    store.i32 %na, %acc_slot, align 4
    %nci = add.i32 %ci, 1
    store.i32 %nci, %i_slot, align 4
    jmp chk
chk_done:
    %out = load.i32 %acc_slot, align 4
    ret %out
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %hist = alloca array(8, i16), align 2
    %buf = alloca array(8, i16), align 2
    %src_h = addr @hist_data
    %src_s = addr @sort_init
    %i_slot = alloca i32, align 4
    store.i32 0, %i_slot, align 4
    jmp init
init:
    %i = load.i32 %i_slot, align 4
    %c = cmp_lt_s.i32 %i, 8
    br %c, init_body, run
init_body:
    %off = shl.i32 %i, 1
    %hp = ptr_add.i32 %hist, %off
    store.i16 0, %hp, align 2
    %sp = ptr_add.i32 %src_s, %off
    %sv = load.i16 %sp, align 2
    %bp = ptr_add.i32 %buf, %off
    store.i16 %sv, %bp, align 2
    %ni = add.i32 %i, 1
    store.i32 %ni, %i_slot, align 4
    jmp init
run:
    %r0 = call @test_dead_ptr_add_hist(%src_h, 8, 7, %hist)
    %h0 = load.i16 %hist, align 2
    %h0z = zext.i32 %h0
    %hp3 = ptr_add.i32 %hist, 6
    %h3 = load.i16 %hp3, align 2
    %h3z = zext.i32 %h3
    %hp6 = ptr_add.i32 %hist, 12
    %h6 = load.i16 %hp6, align 2
    %h6z = zext.i32 %h6
    %r1 = call @test_isort_shared_shl(%buf, 8)
    %t0 = add.i32 %r0, %r1
    %t1 = add.i32 %t0, %h0z
    %t2 = add.i32 %t1, %h3z
    %t3 = add.i32 %t2, %h6z
    %rc = and.i32 %t3, 127
    ret %rc
.endproc
