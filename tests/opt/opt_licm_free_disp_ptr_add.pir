; OPT_LEVEL: -O3
; EXPECT_LIR_FORBIDS: %inv_bp_
; EXPECT_LIR_CONTAINS: %var_bp_
; EXPECT_RET: 0
; Verifies Phase 2A LICM free-displacement ptr_add discipline:
;   1. Multi-offset indexed accesses a[v+1..4] rewrite to in-loop base+var*4 + const_disp
;      (CSE'd by GVN) instead of hoisting 4 separate %inv_bp_ base pointers out of the loop.
;   2. Dominating const ptr_add(base, small_imm) used only by loads/stores folds across
;      blocks without pinning extra live-across-loop pointer registers.
;   3. Loop-invariant loads through a small-offset ptr_add still hoist cleanly.

.proc @unrolled_dot (%a: ptr, %b: ptr, %cfg: ptr, %n4: i64) : i64, cc "c", noinline
entry:
    jmp loop(0, 0)
loop (%v: i64, %acc: i64):
    %cond = cmp_lt_u.i64 %v, %n4
    br %cond, body, done
body:
    ; Invariant load through small const offset (must still hoist!)
    %bias_p = ptr_add.i64 %cfg, 4
    %bias32 = load.i32 %bias_p, align 4
    %bias = zext.i64 %bias32

    ; 4x unrolled shifted-offset array accesses a[v+1..4] and b[v+1..4]
    %v1 = add.i64 %v, 1
    %o1 = shl.i64 %v1, 2
    %pa1 = ptr_add.i64 %a, %o1
    %pb1 = ptr_add.i64 %b, %o1
    %la1 = load.i32 %pa1, align 4
    %lb1 = load.i32 %pb1, align 4
    %xa1 = zext.i64 %la1
    %xb1 = zext.i64 %lb1
    %p1 = mul.i64 %xa1, %xb1
    %s1 = add.i64 %acc, %p1

    %v2 = add.i64 %v, 2
    %o2 = shl.i64 %v2, 2
    %pa2 = ptr_add.i64 %a, %o2
    %pb2 = ptr_add.i64 %b, %o2
    %la2 = load.i32 %pa2, align 4
    %lb2 = load.i32 %pb2, align 4
    %xa2 = zext.i64 %la2
    %xb2 = zext.i64 %lb2
    %p2 = mul.i64 %xa2, %xb2
    %s2 = add.i64 %s1, %p2

    %v3 = add.i64 %v, 3
    %o3 = shl.i64 %v3, 2
    %pa3 = ptr_add.i64 %a, %o3
    %pb3 = ptr_add.i64 %b, %o3
    %la3 = load.i32 %pa3, align 4
    %lb3 = load.i32 %pb3, align 4
    %xa3 = zext.i64 %la3
    %xb3 = zext.i64 %lb3
    %p3 = mul.i64 %xa3, %xb3
    %s3 = add.i64 %s2, %p3

    %v4 = add.i64 %v, 4
    %o4 = shl.i64 %v4, 2
    %pa4 = ptr_add.i64 %a, %o4
    %pb4 = ptr_add.i64 %b, %o4
    %la4 = load.i32 %pa4, align 4
    %lb4 = load.i32 %pb4, align 4
    %xa4 = zext.i64 %la4
    %xb4 = zext.i64 %lb4
    %p4 = mul.i64 %xa4, %xb4
    %s4 = add.i64 %s3, %p4

    %s5 = add.i64 %s4, %bias
    %vn = add.i64 %v, 4
    jmp loop(%vn, %s5)
done:
    ret %acc
.endproc

.proc export @main () : i32, cc "c"
entry:
    %a = alloca.ptr 40, align 16
    %b = alloca.ptr 40, align 16
    %cfg = alloca.ptr 16, align 8
    store.i32 0, %cfg, align 4
    %cfg4 = ptr_add.i64 %cfg, 4
    store.i32 10, %cfg4, align 4
    jmp init(0)
init (%i: i64):
    %c = cmp_lt_u.i64 %i, 10
    br %c, ibody, idone
ibody:
    %off = shl.i64 %i, 2
    %pa = ptr_add.i64 %a, %off
    %pb = ptr_add.i64 %b, %off
    %v32 = trunc.i32 %i
    %bv = add.i32 %v32, 1
    store.i32 %v32, %pa, align 4
    store.i32 %bv, %pb, align 4
    %in = add.i64 %i, 1
    jmp init(%in)
idone:
    ; v=0..7 -> indices 1..8: sum_{k=1..8} k*(k+1) = 2+6+12+20+30+42+56+72 = 240, plus 2*10 = 260
    %res = call @unrolled_dot(%a, %b, %cfg, 8)
    %ok = cmp_eq.i64 %res, 260
    %retv = select.i32 %ok, 0, 1
    ret %retv
.endproc
