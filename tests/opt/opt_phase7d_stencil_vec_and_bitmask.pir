; OPT_LEVEL: -O3
; EXPECT_RET: 0
; EXPECT_LIR_CONTAINS: load.v2f64
; EXPECT_LIR_CONTAINS: 4294977024
; EXPECT_LIR_FORBIDS: trunc.i8
;
; Phase 7D regression test:
;   1. 2D stencil loop vectorization (I+1 / I-1 offset unit-stride multi-array loop
;      with un-hoisted base+const ptr_add, modeling f77_shallow CALC1/CALC2/CALC3)
;   2. Small-set equality-chain -> bitmask range-test folding (zero-base {9,10,13,32}
;      -> mask 0x100002600 = 4294977024, and shifted-base {100,105,120,140})
;   3. Known-condition jump-threading (`br %c` merge block threaded away)
;   4. Duplicate low-byte extraction CSE (`zext(trunc.i8(x))` + `and(x, 255)`)

.target "x86_64-unknown-linux-gnu"

.proc @stencil_calc (%out: ptr noalias, %a: ptr noalias, %b: ptr noalias, %row_off: i64) : void, cc "c", noinline
entry:
    %arow = ptr_add.i64 %a, %row_off
    %brow = ptr_add.i64 %b, %row_off
    %orow = ptr_add.i64 %out, %row_off
    jmp hdr(0)
hdr (%i: i64):
    %c = cmp_lt_s.i64 %i, 64
    br %c, body, done
body:
    ; Un-hoisted inner constant-offset base ptr_add (mirrors LICM free-disp ptr_add)
    %a_next_base = ptr_add.i64 %arow, 8
    %b_prev_base = ptr_add.i64 %brow, -8
    %off = shl.i64 %i, 3
    %pa0 = ptr_add.i64 %arow, %off [inbounds]
    %pa1 = ptr_add.i64 %a_next_base, %off [inbounds]
    %pb0 = ptr_add.i64 %brow, %off [inbounds]
    %pb1 = ptr_add.i64 %b_prev_base, %off [inbounds]
    %po  = ptr_add.i64 %orow, %off [inbounds]
    %va0 = load.f64 %pa0, align 8
    %va1 = load.f64 %pa1, align 8
    %vb0 = load.f64 %pb0, align 8
    %vb1 = load.f64 %pb1, align 8
    %da  = fsub.f64 %va1, %va0 [fast]
    %db  = fadd.f64 %vb0, %vb1 [fast]
    %s   = fmul.f64 0.5, %db [fast]
    %res = fsub.f64 %da, %s [fast]
    store.f64 %res, %po, align 8
    %ni = add.i64 %i, 1
    jmp hdr(%ni)
done:
    ret
.endproc

.proc @is_ws_or_break (%x: i32) : i32, cc "c", noinline
entry:
    %c0 = cmp_eq.i32 %x, 32
    br %c0, hit, n1
n1:
    %c1 = cmp_eq.i32 %x, 9
    br %c1, hit, n2
n2:
    %c2 = cmp_eq.i32 %x, 13
    br %c2, hit, n3
n3:
    %c3 = cmp_eq.i32 %x, 10
    br %c3, hit, miss
hit:
    ret 1
miss:
    ret 0
.endproc

.proc @is_shifted_set (%x: i32) : i32, cc "c", noinline
entry:
    %c0 = cmp_eq.i32 %x, 100
    br %c0, hit, n1
n1:
    %c1 = cmp_eq.i32 %x, 105
    br %c1, hit, n2
n2:
    %c2 = cmp_eq.i32 %x, 120
    br %c2, hit, n3
n3:
    %c3 = cmp_eq.i32 %x, 140
    br %c3, hit, miss
hit:
    ret 1
miss:
    ret 0
.endproc

.proc @known_cond_thread (%a: i32, %b: i32) : i32, cc "c", noinline
entry:
    %c = cmp_eq.i32 %a, 226
    br %c, left, merge
left:
    %d = cmp_eq.i32 %b, 128
    br %d, hit, merge
merge:
    br %c, hit2, miss
hit:
    ret 10
hit2:
    ret 20
miss:
    ret 30
.endproc

.proc @dup_low_byte_cse (%x: i64) : i64, cc "c", noinline
entry:
    %m1 = and.i64 %x, 255
    %t8 = trunc.i8 %x
    %m2 = zext.i64 %t8
    %s  = add.i64 %m1, %m2
    ret %s
.endproc

.proc export @main () : i32, cc "c"
entry:
    ; 1. Verify stencil_calc over 66 f64 elements (row_off = 8 so b[-1] is valid)
    %a   = alloca.ptr 544, align 32
    %b   = alloca.ptr 544, align 32
    %out = alloca.ptr 544, align 32
    jmp init(0)
init (%i: i64):
    %ic = cmp_lt_s.i64 %i, 68
    br %ic, ibody, idone
ibody:
    %off = shl.i64 %i, 3
    %pa  = ptr_add.i64 %a, %off
    %pb  = ptr_add.i64 %b, %off
    %po  = ptr_add.i64 %out, %off
    %fi  = sitofp.f64 %i
    %va  = fmul.f64 %fi, 2.0
    %vb  = fadd.f64 %fi, 1.0
    store.f64 %va, %pa, align 8
    store.f64 %vb, %pb, align 8
    store.f64 0.0, %po, align 8
    %ni = add.i64 %i, 1
    jmp init(%ni)
idone:
    call @stencil_calc(%out, %a, %b, 8)
    ; For index k = i+1 (k = 1..64):
    ;   a[k+1]-a[k] = 2.0
    ;   0.5*(b[k]+b[k-1]) = 0.5*((k+1)+k) = k + 0.5
    ;   out[k] = 2.0 - (k + 0.5) = 1.5 - k
    ; Sum_{k=1..64} (1.5 - k) = 64*1.5 - 64*65/2 = 96 - 2080 = -1984.0
    jmp chk_s(0, 0.0)
chk_s (%j: i64, %acc: f64):
    %jc = cmp_lt_s.i64 %j, 64
    br %jc, cbody, cdone
cbody:
    %jp1 = add.i64 %j, 1
    %joff = shl.i64 %jp1, 3
    %pout = ptr_add.i64 %out, %joff
    %ov = load.f64 %pout, align 8
    %nacc = fadd.f64 %acc, %ov
    %nj = add.i64 %j, 1
    jmp chk_s(%nj, %nacc)
cdone:
    %sum_i = fptosi.i32 %acc
    %ok_s = cmp_eq.i32 %sum_i, -1984
    br %ok_s, test_bm, fail1

test_bm:
    ; 2. Check bitmask folding on all x in [-10..260]
    jmp bm_loop(-10, 0, 0)
bm_loop (%x: i32, %cnt1: i32, %cnt2: i32):
    %bc = cmp_le_s.i32 %x, 260
    br %bc, bm_body, bm_done
bm_body:
    %r1 = call @is_ws_or_break(%x)
    %r2 = call @is_shifted_set(%x)
    %nc1 = add.i32 %cnt1, %r1
    %nc2 = add.i32 %cnt2, %r2
    %nx = add.i32 %x, 1
    jmp bm_loop(%nx, %nc1, %nc2)
bm_done:
    %ok_bm1 = cmp_eq.i32 %cnt1, 4
    br %ok_bm1, chk_bm2, fail2
chk_bm2:
    %ok_bm2 = cmp_eq.i32 %cnt2, 4
    br %ok_bm2, chk_bm_sp, fail3
chk_bm_sp:
    %w1 = call @is_ws_or_break(32)
    %w2 = call @is_ws_or_break(9)
    %w3 = call @is_ws_or_break(10)
    %w4 = call @is_ws_or_break(13)
    %w5 = call @is_ws_or_break(33)
    %w6 = call @is_shifted_set(100)
    %w7 = call @is_shifted_set(140)
    %w8 = call @is_shifted_set(141)
    %ws1 = add.i32 %w1, %w2
    %ws2 = add.i32 %w3, %w4
    %ws3 = add.i32 %ws1, %ws2
    %ws4 = add.i32 %ws3, %w6
    %ws5 = add.i32 %ws4, %w7
    %ws6 = sub.i32 %ws5, %w5
    %ws7 = sub.i32 %ws6, %w8
    %ok_sp = cmp_eq.i32 %ws7, 6
    br %ok_sp, test_th, fail4

test_th:
    ; 3. Known-condition jump threading
    %t1 = call @known_cond_thread(226, 128)
    %t2 = call @known_cond_thread(226, 99)
    %t3 = call @known_cond_thread(10, 128)
    %ts1 = add.i32 %t1, %t2
    %ts2 = add.i32 %ts1, %t3
    %ok_th = cmp_eq.i32 %ts2, 60
    br %ok_th, test_cse, fail5

test_cse:
    ; 4. Low-byte CSE
    %d1 = call @dup_low_byte_cse(0x123456789ABCDEF5)
    %ok_d1 = cmp_eq.i64 %d1, 490
    br %ok_d1, pass, fail6

pass:
    ret 0
fail1:
    ret 1
fail2:
    ret 2
fail3:
    ret 3
fail4:
    ret 4
fail5:
    ret 5
fail6:
    ret 6
.endproc
