; OPT_LEVEL: -O3
; EXPECT_LIR_CONTAINS: load.v8i8
; EXPECT_LIR_CONTAINS: sext.v8i16
; EXPECT_RET: 0
; Tests Phase 7C generalized 2-level outer-loop reduction-nest vectorization:
;   1. Unit-stride outer-index column sum (Mode B scalar-unrolled div epilogue)
;   2. Unit-stride outer-index column sum with vectorizable clamp epilogue (Mode A)

.target "aarch64-apple-darwin"

.data @mat, array(768, i8), align 8
    .zero
.enddata
.data @out_avg, array(16, i8), align 8
    .zero
.enddata
.data @out_clmp, array(16, i8), align 8
    .zero
.enddata

.proc @col_avg () : void, cc "c", noinline
entry:
    jmp ohdr(0)
ohdr (%h: i32):
    %oc = cmp_lt_s.i32 %h, 16
    br %oc, opre, odone
opre:
    %h64 = sext.i64 %h
    jmp ihdr(0, 0)
ihdr (%t: i32, %sum: i32):
    %ic = cmp_lt_s.i32 %t, 48
    br %ic, ibody, oepi
ibody:
    %base = addr @mat
    %t64  = sext.i64 %t
    %row  = shl.i64 %t64, 4
    %rp   = ptr_add.i64 %base, %row [inbounds]
    %ep   = ptr_add.i64 %rp, %h64 [inbounds]
    %v8   = load.i8 %ep, align 1
    %v32  = sext.i32 %v8
    %nsum = add.i32 %sum, %v32 [unsafe_s]
    %nt   = add.i32 %t, 1 [unsafe_s]
    jmp ihdr(%nt, %nsum)
oepi:
    %obase = addr @out_avg
    %op    = ptr_add.i64 %obase, %h64 [inbounds]
    %q     = div_s.i32 %sum, 48 [unsafe]
    %q8    = trunc.i8 %q
    store.i8 %q8, %op, align 1
    %nh    = add.i32 %h, 1 [unsafe_s]
    jmp ohdr(%nh)
odone:
    ret
.endproc

.proc @col_sum_clamp () : void, cc "c", noinline
entry:
    jmp ohdr(0)
ohdr (%h: i32):
    %oc = cmp_lt_s.i32 %h, 16
    br %oc, opre, odone
opre:
    %h64 = sext.i64 %h
    jmp ihdr(0, 0)
ihdr (%t: i32, %sum: i32):
    %ic = cmp_lt_s.i32 %t, 8
    br %ic, ibody, oepi
ibody:
    %base = addr @mat
    %t64  = sext.i64 %t
    %row  = shl.i64 %t64, 4
    %rp   = ptr_add.i64 %base, %row [inbounds]
    %ep   = ptr_add.i64 %rp, %h64 [inbounds]
    %v8   = load.i8 %ep, align 1
    %v32  = sext.i32 %v8
    %nsum = add.i32 %sum, %v32 [unsafe_s]
    %nt   = add.i32 %t, 1 [unsafe_s]
    jmp ihdr(%nt, %nsum)
oepi:
    %lt0   = cmp_lt_s.i32 %sum, 0
    %gt64  = cmp_gt_s.i32 %sum, 64
    %tr    = trunc.i8 %sum
    %s1    = select.i8 %gt64, 64, %tr
    %s2    = select.i8 %lt0, 0, %s1
    %obase = addr @out_clmp
    %op    = ptr_add.i64 %obase, %h64 [inbounds]
    store.i8 %s2, %op, align 1
    %nh    = add.i32 %h, 1 [unsafe_s]
    jmp ohdr(%nh)
odone:
    ret
.endproc

.proc export @main () : i32, cc "c"
entry:
    %base = addr @mat
    jmp init(0)
init (%i: i32):
    %c = cmp_lt_s.i32 %i, 768
    br %c, ib, idone
ib:
    %col = and.i32 %i, 15
    %val = sub.i32 %col, 4
    %v8  = trunc.i8 %val
    %i64 = sext.i64 %i
    %p   = ptr_add.i64 %base, %i64 [inbounds]
    store.i8 %v8, %p, align 1
    %ni  = add.i32 %i, 1
    jmp init(%ni)
idone:
    call @col_avg()
    call @col_sum_clamp()
    %a0  = addr @out_avg
    %c0  = addr @out_clmp
    ; Column 0: val = -4 -> avg = -4, sum8 = -32 -> clamp = 0
    ; Column 10: val = 6 -> avg = 6, sum8 = 48 -> clamp = 48
    ; Column 15: val = 11 -> avg = 11, sum8 = 88 -> clamp = 64
    %pa0 = load.i8 %a0, align 1
    %p10 = ptr_add.i64 %a0, 10
    %pa10 = load.i8 %p10, align 1
    %p15 = ptr_add.i64 %a0, 15
    %pa15 = load.i8 %p15, align 1
    %pc0 = load.i8 %c0, align 1
    %q10 = ptr_add.i64 %c0, 10
    %pc10 = load.i8 %q10, align 1
    %q15 = ptr_add.i64 %c0, 15
    %pc15 = load.i8 %q15, align 1

    %ok0 = cmp_eq.i8 %pa0, -4
    %ok1 = cmp_eq.i8 %pa10, 6
    %ok2 = cmp_eq.i8 %pa15, 11
    %ok3 = cmp_eq.i8 %pc0, 0
    %ok4 = cmp_eq.i8 %pc10, 48
    %ok5 = cmp_eq.i8 %pc15, 64
    %m01 = and.i8 %ok0, %ok1
    %m23 = and.i8 %ok2, %ok3
    %m45 = and.i8 %ok4, %ok5
    %m03 = and.i8 %m01, %m23
    %all = and.i8 %m03, %m45
    %ret = select.i32 %all, 0, 1
    ret %ret
.endproc
