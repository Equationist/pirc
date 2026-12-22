; OPT_LEVEL: -O3
; EXPECT_RET: 0
; Tests Phase 7C RVV 1.0 strided load (vlse8.v), scalar-vector widening MAC (vwmacc.vx),
; vector integer min/max clamp (vmin.vv / vmax.vv), and scalar fused CMP+CMOV.
; Verified both via LIR interpreter and via RV64 RVV 128/256/512 (-S and --direct-obj -c) on QEMU.

.target "riscv64-unknown-elf"

.data @x_vec, array(16, i8), align 8
    .zero
.enddata
.data @w_mat, array(256, i8), align 8
    .zero
.enddata
.data @bias, array(16, i32), align 8
    .zero
.enddata
.data @cmult, array(16, i32), align 8
    .zero
.enddata
.data @y_out, array(16, i8), align 8
    .zero
.enddata

.proc @pw1x1_relu6 () : void, cc "c", noinline
entry:
    jmp ohdr(0)
ohdr (%oc: i32):
    %oc_c = cmp_lt_s.i32 %oc, 16
    br %oc_c, opre, odone
opre:
    %oc64  = sext.i64 %oc
    %oc4   = shl.i64 %oc64, 2
    %bbase = addr @bias
    %bp    = ptr_add.i64 %bbase, %oc4 [inbounds]
    %bval  = load.i32 %bp, align 4
    %wbase = addr @w_mat
    %wrow  = shl.i64 %oc64, 4
    %wrp   = ptr_add.i64 %wbase, %wrow [inbounds]
    jmp ihdr(0, %bval)
ihdr (%ic: i32, %acc: i32):
    %ic_c = cmp_lt_s.i32 %ic, 16
    br %ic_c, ibody, oepi
ibody:
    %ic64  = sext.i64 %ic
    %xbase = addr @x_vec
    %xp    = ptr_add.i64 %xbase, %ic64 [inbounds]
    %x8    = load.i8 %xp, align 1
    %x32   = sext.i32 %x8
    %wp    = ptr_add.i64 %wrp, %ic64 [inbounds]
    %w8    = load.i8 %wp, align 1
    %w32   = sext.i32 %w8
    %prod  = mul.i32 %x32, %w32 [unsafe_s]
    %nacc  = add.i32 %acc, %prod [unsafe_s]
    %nic   = add.i32 %ic, 1 [unsafe_s]
    jmp ihdr(%nic, %nacc)
oepi:
    %mbase = addr @cmult
    %mp    = ptr_add.i64 %mbase, %oc4 [inbounds]
    %mval  = load.i32 %mp, align 4
    %sc0   = mul.i32 %acc, %mval [unsafe_s]
    %sc1   = add.i32 %sc0, 128 [unsafe_s]
    %sc2   = sar.i32 %sc1, 8
    %lt0   = cmp_lt_s.i32 %sc2, 0
    %gt64  = cmp_gt_s.i32 %sc2, 64
    %tr    = trunc.i8 %sc2
    %cl1   = select.i8 %gt64, 64, %tr
    %cl2   = select.i8 %lt0, 0, %cl1
    %ybase = addr @y_out
    %yp    = ptr_add.i64 %ybase, %oc64 [inbounds]
    store.i8 %cl2, %yp, align 1
    %noc   = add.i32 %oc, 1 [unsafe_s]
    jmp ohdr(%noc)
odone:
    ret
.endproc

.proc @clamp_scalar (%x: i32, %lo: i32, %hi: i32) : i32, cc "c", noinline
entry:
    %c1 = cmp_lt_s.i32 %x, %lo
    %s1 = select.i32 %c1, %lo, %x
    %c2 = cmp_gt_s.i32 %s1, %hi
    %s2 = select.i32 %c2, %hi, %s1
    ret %s2
.endproc

.proc export @main () : i32, cc "c"
entry:
    %xb = addr @x_vec
    %wb = addr @w_mat
    %bb = addr @bias
    %mb = addr @cmult
    jmp i1(0)
i1 (%i: i32):
    %c1 = cmp_lt_s.i32 %i, 16
    br %c1, i1b, i2p
i1b:
    %i64 = sext.i64 %i
    %xp  = ptr_add.i64 %xb, %i64
    %xv  = add.i32 %i, 1
    %x8  = trunc.i8 %xv
    store.i8 %x8, %xp, align 1
    %off = shl.i64 %i64, 2
    %bp  = ptr_add.i64 %bb, %off
    %mp  = ptr_add.i64 %mb, %off
    %bv  = sub.i32 %i, 4
    %bv2 = mul.i32 %bv, 50
    store.i32 %bv2, %bp, align 4
    store.i32 8, %mp, align 4
    %ni  = add.i32 %i, 1
    jmp i1(%ni)
i2p:
    jmp i2(0)
i2 (%k: i32):
    %c2 = cmp_lt_s.i32 %k, 256
    br %c2, i2b, run
i2b:
    %k64 = sext.i64 %k
    %wp  = ptr_add.i64 %wb, %k64
    %row = shr.i32 %k, 4
    %wv  = sub.i32 %row, 5
    %w8  = trunc.i8 %wv
    store.i8 %w8, %wp, align 1
    %nk  = add.i32 %k, 1
    jmp i2(%nk)
run:
    call @pw1x1_relu6()
    %yb = addr @y_out
    ; sum_{ic=0..15} (ic+1) = 136
    ; oc=0: acc = -200 + 136*(-5) = -880 -> clamp 0
    ; oc=7: acc = 150 + 136*(2)   = 422 -> (422*8+128)>>8 = 13
    ; oc=15: acc = 550 + 136*(10) = 1910 -> (1910*8+128)>>8 = 60
    %y0 = load.i8 %yb, align 1
    %p7 = ptr_add.i64 %yb, 7
    %y7 = load.i8 %p7, align 1
    %p15 = ptr_add.i64 %yb, 15
    %y15 = load.i8 %p15, align 1

    %sc1 = call @clamp_scalar(-50, 0, 100)
    %sc2 = call @clamp_scalar(42, 0, 100)
    %sc3 = call @clamp_scalar(250, 0, 100)

    %ok0 = cmp_eq.i8 %y0, 0
    %ok1 = cmp_eq.i8 %y7, 13
    %ok2 = cmp_eq.i8 %y15, 60
    %ok3 = cmp_eq.i32 %sc1, 0
    %ok4 = cmp_eq.i32 %sc2, 42
    %ok5 = cmp_eq.i32 %sc3, 100
    %m01 = and.i8 %ok0, %ok1
    %m23 = and.i8 %ok2, %ok3
    %m45 = and.i8 %ok4, %ok5
    %m03 = and.i8 %m01, %m23
    %all = and.i8 %m03, %m45
    %ret = select.i32 %all, 0, 1
    ret %ret
.endproc
