; OPT_LEVEL: -O3
; EXPECT_RET: 0
; EXPECT_LIR_CONTAINS: add.v4i32
; EXPECT_LIR_CONTAINS: store.v4i32
; EXPECT_LIR_CONTAINS: fadd.v2f64
; EXPECT_LIR_CONTAINS: store.v2f64
; EXPECT_LIR_CONTAINS: .dbg_value !v_lane, undef
; EXPECT_LIR_CONTAINS: .dbg_value !v_red, undef
; EXPECT_LIR_CONTAINS: .dbg_value !v_val, undef
; Regression (B2): Debug non-interference (PIR.md 5.12) in loop_vec and slp_vec.
; .dbg_value inside loop header/body and inside SLP store/reduction blocks must
; NOT inhibit vectorization and must pass --verify-lir cleanly.

.file 0, "vec_dbg.c"

.dbg_cu !cu0, producer="pirc", lang="c99", dir="/src", opt=3
.dbg_base !t_i32, name="int", bits=32, enc=signed
.dbg_base !t_f64, name="double", bits=64, enc=float
.dbg_proc_type !t_fn, ret=!t_i32, params=(!t_i32)
.dbg_proc !sp_lv, name="lv_dbg", link="lv_dbg", file=0, line=1, type=!t_fn, scope=!cu0
.dbg_var !v_iv, name="i", type=!t_i32, file=0, line=2, scope=!sp_lv
.dbg_var !v_val, name="val", type=!t_i32, file=0, line=3, scope=!sp_lv
.dbg_proc !sp_slp, name="slp_dbg", link="slp_dbg", file=0, line=10, type=!t_fn, scope=!cu0
.dbg_var !v_lane, name="lane0", type=!t_f64, file=0, line=11, scope=!sp_slp
.dbg_var !v_red, name="psum", type=!t_i32, file=0, line=12, scope=!sp_slp

.data @src_i32, array(16, i32), align 16
    .i32 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16
.enddata
.data @dst_i32, array(16, i32), align 16
    .zero
.enddata
.data @dst_rot, array(16, i32), align 16
    .zero
.enddata
.data @src_f64, array(2, f64), align 16
    .f64 1.5, 2.5
.enddata
.data @dst_f64, array(2, f64), align 16
    .zero
.enddata

.proc @lv_dbg (%dst: ptr noalias, %src: ptr noalias, %n: i64) : void, cc "c", nounwind, noinline, !dbg !sp_lv
entry:
    jmp hdr(0)
hdr (%i: i64):
    .loc 0, 2, 5, scope !sp_lv
    .dbg_value !v_iv, %i
    %ok = cmp_lt_s.i64 %i, %n
    .dbg_value !v_iv, %ok
    br %ok, body, exit
body:
    .loc 0, 3, 5, scope !sp_lv
    %off = shl.i64 %i, 2
    %sp = ptr_add.i64 %src, %off
    %v = load.i32 %sp, align 4
    .dbg_value !v_val, %v
    %v2 = add.i32 %v, 10
    .dbg_value !v_val, %v2
    %dp = ptr_add.i64 %dst, %off
    store.i32 %v2, %dp, align 4
    %i1 = add.i64 %i, 1
    jmp hdr(%i1)
exit:
    ret
.endproc

.proc @lv_rot_dbg (%dst: ptr noalias, %src: ptr noalias, %n: i64) : void, cc "c", nounwind, noinline, !dbg !sp_lv
entry:
    jmp loop(0)
loop (%i: i64):
    .dbg_value !v_iv, %i
    %off = shl.i64 %i, 2
    %sp = ptr_add.i64 %src, %off
    %v = load.i32 %sp, align 4
    .dbg_value !v_val, %v
    %v2 = add.i32 %v, 20
    %dp = ptr_add.i64 %dst, %off
    store.i32 %v2, %dp, align 4
    %i1 = add.i64 %i, 1
    %ok = cmp_lt_s.i64 %i1, %n
    .dbg_value !v_iv, %ok
    br %ok, loop(%i1), exit_blk
exit_blk:
    .dbg_value !v_val, %v2
    jmp exit
exit:
    ret
.endproc

.proc @lv_red_dbg (%src: ptr noalias, %n: i64) : i32, cc "c", nounwind, noinline, !dbg !sp_lv
entry:
    jmp hdr(0, 0)
hdr (%i: i64, %acc: i32):
    .dbg_value !v_iv, %i
    %ok = cmp_lt_s.i64 %i, %n
    .dbg_value !v_val, %acc
    br %ok, body, exit
body:
    %off = shl.i64 %i, 2
    %sp = ptr_add.i64 %src, %off
    %v = load.i32 %sp, align 4
    .dbg_value !v_val, %v
    %acc1 = add.i32 %acc, %v
    %i1 = add.i64 %i, 1
    jmp hdr(%i1, %acc1)
exit:
    ret %acc
.endproc

.proc @slp_store_dbg (%src: ptr noalias, %dst: ptr noalias) : void, cc "c", nounwind, noinline, !dbg !sp_slp
entry:
    .loc 0, 11, 5, scope !sp_slp
    %a0 = load.f64 %src, align 8
    .dbg_value !v_lane, %a0
    %src1 = ptr_add.i64 %src, 8
    %a1 = load.f64 %src1, align 8
    %b0 = fadd.f64 %a0, 3.0
    .dbg_value !v_lane, %b0
    %b1 = fadd.f64 %a1, 3.0
    store.f64 %b0, %dst, align 8
    %dst1 = ptr_add.i64 %dst, 8
    store.f64 %b1, %dst1, align 8
    ret
.endproc

.proc @slp_red_dbg (%p: ptr noalias) : i32, cc "c", nounwind, noinline, !dbg !sp_slp
entry:
    .loc 0, 12, 5, scope !sp_slp
    %p1 = ptr_add.i64 %p, 4
    %p2 = ptr_add.i64 %p, 8
    %p3 = ptr_add.i64 %p, 12
    %p4 = ptr_add.i64 %p, 16
    %p5 = ptr_add.i64 %p, 20
    %p6 = ptr_add.i64 %p, 24
    %p7 = ptr_add.i64 %p, 28
    %v0 = load.i32 %p, align 4
    %v1 = load.i32 %p1, align 4
    %v2 = load.i32 %p2, align 4
    %v3 = load.i32 %p3, align 4
    %v4 = load.i32 %p4, align 4
    %v5 = load.i32 %p5, align 4
    %v6 = load.i32 %p6, align 4
    %v7 = load.i32 %p7, align 4
    %s1 = add.i32 %v0, %v1
    .dbg_value !v_red, %s1
    %s2 = add.i32 %s1, %v2
    %s3 = add.i32 %s2, %v3
    .dbg_value !v_red, %s3
    %s4 = add.i32 %s3, %v4
    %s5 = add.i32 %s4, %v5
    %s6 = add.i32 %s5, %v6
    %s7 = add.i32 %s6, %v7
    ret %s7
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %ps = addr @src_i32
    %pd = addr @dst_i32
    call @lv_dbg(%pd, %ps, 16)
    %d0 = load.i32 %pd, align 4
    %pd15 = ptr_add.i64 %pd, 60
    %d15 = load.i32 %pd15, align 4
    %ok0 = cmp_eq.i32 %d0, 11
    %ok1 = cmp_eq.i32 %d15, 26

    %rsum = call @lv_red_dbg(%ps, 16)
    %ok2 = cmp_eq.i32 %rsum, 136

    %pr = addr @dst_rot
    call @lv_rot_dbg(%pr, %ps, 16)
    %r0 = load.i32 %pr, align 4
    %pr15 = ptr_add.i64 %pr, 60
    %r15 = load.i32 %pr15, align 4
    %ok_r0 = cmp_eq.i32 %r0, 21
    %ok_r15 = cmp_eq.i32 %r15, 36
    %ok_rot = and.i8 %ok_r0, %ok_r15

    %fs = addr @src_f64
    %fd = addr @dst_f64
    call @slp_store_dbg(%fs, %fd)
    %f0 = load.f64 %fd, align 8
    %fd1 = ptr_add.i64 %fd, 8
    %f1 = load.f64 %fd1, align 8
    %fsum = fadd.f64 %f0, %f1
    %fi = fptosi.i32 %fsum
    %ok3 = cmp_eq.i32 %fi, 10

    %sred = call @slp_red_dbg(%ps)
    %ok4 = cmp_eq.i32 %sred, 36

    %a = and.i8 %ok0, %ok1
    %b = and.i8 %ok2, %ok3
    %c = and.i8 %a, %b
    %d = and.i8 %c, %ok4
    %all = and.i8 %d, %ok_rot
    %retv = select.i32 %all, 0, 1
    ret %retv
.endproc
