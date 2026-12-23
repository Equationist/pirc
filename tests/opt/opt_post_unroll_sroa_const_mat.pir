; OPT_LEVEL: -O3
; EXPECT_RET: 0
; EXPECT_LIR_FORBIDS: alloca.ptr 64
; EXPECT_LIR_FORBIDS: call @memcpy
; Regression test: post-unroll SROA + dominator-propagated initialization for
; memcpy between unrolled local 4x4 matrices (Ada Kalman Q12 pattern).

.target "aarch64-apple-darwin"

.proc extern @memcpy (%dst: ptr, %src: ptr, %n: i64) : ptr, cc "c"

.proc @mat44_kernel (%x: i32) : i32, cc "c", noinline
entry:
    %f    = alloca.ptr 64, align 4
    %tmp  = alloca.ptr 64, align 4
    %dst  = alloca.ptr 64, align 4
    jmp init_i(0)
init_i (%i: i32):
    %ci = cmp_lt_s.i32 %i, 4
    br %ci, init_j(0), init_diag
init_j (%j: i32):
    %cj = cmp_lt_s.i32 %j, 4
    br %cj, init_body, init_i_next
init_body:
    %row = shl.i32 %i, 2
    %idx = add.i32 %row, %j
    %off = shl.i32 %idx, 2
    %off64 = sext.i64 %off
    %pf = ptr_add.i64 %f, %off64
    store.i32 0, %pf, align 4
    %pt = ptr_add.i64 %tmp, %off64
    store.i32 1, %pt, align 4
    %nj = add.i32 %j, 1
    jmp init_j(%nj)
init_i_next:
    ; Branch outside inner loop writes diagonal of tmp across distinct blocks.
    %is_pos = cmp_ge_s.i32 %x, 0
    br %is_pos, diag_pos, diag_neg
diag_pos:
    %drow0 = mul.i32 %i, 5
    %doff0 = shl.i32 %drow0, 2
    %doff0_64 = sext.i64 %doff0
    %pd0 = ptr_add.i64 %tmp, %doff0_64
    store.i32 %x, %pd0, align 4
    jmp init_i_step
diag_neg:
    %drow1 = mul.i32 %i, 5
    %doff1 = shl.i32 %drow1, 2
    %doff1_64 = sext.i64 %doff1
    %pd1 = ptr_add.i64 %tmp, %doff1_64
    store.i32 2, %pd1, align 4
    jmp init_i_step
init_i_step:
    %ni = add.i32 %i, 1
    jmp init_i(%ni)
init_diag:
    ; Sparse non-zeros on F diagonal = 4096, plus F[0,2] = 256
    store.i32 4096, %f, align 4
    %f11 = ptr_add.i64 %f, 20
    store.i32 4096, %f11, align 4
    %f22 = ptr_add.i64 %f, 40
    store.i32 4096, %f22, align 4
    %f33 = ptr_add.i64 %f, 60
    store.i32 4096, %f33, align 4
    %f02 = ptr_add.i64 %f, 8
    store.i32 256, %f02, align 4
    ; Copy tmp -> dst (64 bytes across unrolled blocks)
    call @memcpy(%dst, %tmp, 64)
    jmp sum_i(0, 0)
sum_i (%si: i32, %acc: i32):
    %cs = cmp_lt_s.i32 %si, 16
    br %cs, sum_body, done
sum_body:
    %soff = shl.i32 %si, 2
    %soff64 = sext.i64 %soff
    %qf = ptr_add.i64 %f, %soff64
    %qd = ptr_add.i64 %dst, %soff64
    %vf = load.i32 %qf, align 4
    %vd = load.i32 %qd, align 4
    %pr = mul.i32 %vf, %vd
    %q  = sar.i32 %pr, 8
    %nacc = add.i32 %acc, %q
    %nsi = add.i32 %si, 1
    jmp sum_i(%nsi, %nacc)
done:
    ret %acc
.endproc

.proc export @main () : i32, cc "c"
entry:
    ; 4 diagonal entries: 4 * ((4096 * 10) >> 8) = 4 * 160 = 640
    ; 1 off-diagonal F[0,2]=256 * tmp[0,2]=1 -> (256 >> 8) = 1
    ; total = 641
    %r = call @mat44_kernel(10)
    %ok = cmp_eq.i32 %r, 641
    %rv = select.i32 %ok, 0, 1
    ret %rv
.endproc
