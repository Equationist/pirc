; EXPECT_RET: 99
; Regression test for Tier 2 optimizations:
; 1. Overlapping small constant-size memmove (inline load-all then store-all, align 4 / 2)
; 2. Param-forwarding trampoline + dominator-guarded multi-param constant-edge jump threading
; 3. Bottom-up inlining with `inline` attr + loop-header/body copy-partner recoloring across cold call

.target "aarch64-apple-darwin"

.proc @cold_bump (%x: i32) : i32, noinline
entry:
    %r = add.i32 %x, 3
    ret %r
.endproc

.proc @leaf_add (%a: i32, %b: i32) : i32, inline
entry:
    %r = add.i32 %a, %b
    ret %r
.endproc

.proc @test_multi_param_thread (%k: i32, %n: i32) : i32, noinline
entry:
    jmp loop(0, 0, 0)
loop (%i: i32, %acc: i32, %flag_in: i32):
    %done = cmp_ge_s.i32 %i, %n
    br %done, exit, body
body:
    %is_cold = cmp_eq.i32 %flag_in, 77
    br %is_cold, cold_arm, hot_arm
cold_arm:
    %cf = call @cold_bump(%flag_in)
    jmp after_cold(%cf)
hot_arm:
    jmp after_cold(%flag_in)
after_cold (%fcur: i32):
    %rem = and.i32 %i, 3
    %c0 = cmp_eq.i32 %rem, 0
    br %c0, p_zero, p_check1
p_zero:
    %v0 = call @leaf_add(%i, %k)
    jmp merge(1, %v0)
p_check1:
    %c1 = cmp_eq.i32 %rem, 1
    br %c1, p_one, p_miss
p_one:
    %v1 = mul.i32 %i, 2
    jmp tramp(1, %v1)
p_miss:
    jmp tramp(0, %acc)
tramp (%tf: i32, %tv: i32):
    jmp merge(%tf, %tv)
merge (%mf: i32, %mv: i32):
    %ok = cmp_ne.i32 %mf, 0
    br %ok, use_val, skip
use_val:
    %a2 = add.i32 %acc, %mv
    jmp next(%a2)
skip:
    %a3 = add.i32 %acc, 1
    jmp next(%a3)
next (%nacc: i32):
    %ni = add.i32 %i, 1
    jmp loop(%ni, %nacc, %fcur)
exit:
    ret %acc
.endproc

.proc @test_small_overlap_memmove () : i32, noinline
entry:
    %buf = alloca array(6, i32), align 4
    %p0 = elem_ptr i32, %buf, 0
    %p1 = elem_ptr i32, %buf, 1
    %p2 = elem_ptr i32, %buf, 2
    %p3 = elem_ptr i32, %buf, 3
    %p4 = elem_ptr i32, %buf, 4
    %p5 = elem_ptr i32, %buf, 5
    store.i32 1, %p0, align 4
    store.i32 2, %p1, align 4
    store.i32 3, %p2, align 4
    store.i32 4, %p3, align 4
    store.i32 5, %p4, align 4
    store.i32 6, %p5, align 4
    memmove %p2, %p0, 12, align 4
    memmove %p0, %p1, 12, align 4
    %v0 = load.i32 %p0, align 4
    %v1 = load.i32 %p1, align 4
    %v2 = load.i32 %p2, align 4
    %v3 = load.i32 %p3, align 4
    %v4 = load.i32 %p4, align 4
    %v5 = load.i32 %p5, align 4
    %t1 = mul.i32 %v1, 2
    %t2 = mul.i32 %v2, 3
    %t3 = mul.i32 %v3, 4
    %t4 = mul.i32 %v4, 5
    %t5 = mul.i32 %v5, 6
    %s0 = add.i32 %v0, %t1
    %s1 = add.i32 %s0, %t2
    %s2 = add.i32 %s1, %t3
    %s3 = add.i32 %s2, %t4
    %s4 = add.i32 %s3, %t5
    ret %s4
.endproc

.proc export @main () : i32, cc "c"
entry:
    %a = call @test_multi_param_thread(5, 8)
    %b = call @test_small_overlap_memmove()
    %r = add.i32 %a, %b
    ret %r
.endproc
