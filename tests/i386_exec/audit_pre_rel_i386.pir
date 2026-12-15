; Regression tests for pre-release Tier-1 audit on i386:
; 1. Volatile load/store/RMW preservation (no STLF forwarding, dead-store elim, or CISC RMW folding).
; 2. Overlapping 4-byte stack STLF accesses (must invalidate overlapping stores and mark overlapping loads read).
; 3. Pass 0c must not rewrite `mov ecx, R; shl/shr/sar/ror ecx, cl; mov R, ecx` clobbering CL.
; 4. i386_analyze_loop_sr: latch trampoline with pred_cnt > 1 and shared mul(iv, inv) with non-fused shl/extra use.

.data @arr_a, array(16, i32), align 4
    .i32 3, 5, 7, 11, 13, 17, 19, 23
    .i32 29, 31, 37, 41, 43, 47, 53, 59
.enddata

.data @arr_b, array(16, i32), align 4
    .i32 1, 2, 3, 4, 5, 6, 7, 8
    .i32 9, 10, 11, 12, 13, 14, 15, 16
.enddata

; 1. Volatile RMW and consecutive volatile stores/loads on stack slot and pointer.
.proc @i386_volatile_rmw (%p: ptr) : i32, cc "c", nounwind, noinline
entry:
    %slot = alloca i32, align 4
    store.i32 10, %slot, align 4 [volatile]
    store.i32 25, %slot, align 4 [volatile]
    %v0 = load.i32 %slot, align 4 [volatile]
    %v1 = add.i32 %v0, 7
    store.i32 %v1, %slot, align 4 [volatile]
    %v2 = load.i32 %slot, align 4 [volatile]

    %p0 = load.i32 %p, align 4 [volatile]
    %p1 = add.i32 %p0, 3
    store.i32 %p1, %p, align 4 [volatile]
    %p2 = load.i32 %p, align 4 [volatile]

    %sum = add.i32 %v2, %p2
    ret %sum
.endproc

; 2. Overlapping 4-byte stack accesses (offsets 0 and 2 in an 8-byte alloca).
.proc @i386_overlap_stlf (%a: i32, %b: i32, %c: i32) : i32, cc "c", nounwind, noinline
entry:
    %buf = alloca array(2, i32), align 4
    %p0 = ptr_add.i32 %buf, 0
    %p2 = ptr_add.i32 %buf, 2
    %p4 = ptr_add.i32 %buf, 4
    store.i32 0, %p4, align 4

    ; Store at +0, then partially overwrite at +2, then load at +0 (must NOT forward stale %a!).
    store.i32 %a, %p0, align 4
    store.i32 %b, %p2, align 2
    %r0 = load.i32 %p0, align 4

    ; Store at +0, load overlapping +2, then overwrite +0 (first store at +0 must NOT be deleted as dead!).
    store.i32 %a, %p0, align 4
    %r1 = load.i32 %p2, align 2
    store.i32 %c, %p0, align 4
    %r2 = load.i32 %p0, align 4

    %t0 = xor.i32 %r0, %r1
    %res = xor.i32 %t0, %r2
    ret %res
.endproc

; 3. Variable shift with high register pressure (exercises shl_cl / shr_cl / sar_cl and Pass 0c).
.proc @i386_cl_shift_pressure (%a: i32, %b: i32, %c: i32, %d: i32, %e: i32, %f: i32) : i32, cc "c", nounwind, noinline
entry:
    %s1 = shl.i32 %a, %a
    %s2 = shr.i32 %b, %b
    %s3 = sar.i32 %c, %c
    %s4 = shl.i32 %d, %e
    %s5 = shr.i32 %e, %f
    %s6 = sar.i32 %f, %a
    %x0 = add.i32 %s1, %s2
    %x1 = add.i32 %s3, %s4
    %x2 = add.i32 %s5, %s6
    %y0 = add.i32 %x0, %x1
    %y1 = add.i32 %y0, %x2
    %y2 = add.i32 %y1, %a
    %y3 = add.i32 %y2, %b
    %y4 = add.i32 %y3, %c
    %y5 = add.i32 %y4, %d
    %y6 = add.i32 %y5, %e
    %y7 = add.i32 %y6, %f
    ret %y7
.endproc

; 4a. Loop SR with shared mul(iv, stride): shl1 is fused, shl2 has extra non-SR use (must NOT fuse mul!).
.proc @i386_sr_shared_mul_partial (%pa: ptr, %pb: ptr, %stride: i32, %n: i32) : i32, cc "c", nounwind, noinline
entry:
    %ok = cmp_gt_s.i32 %n, 0
    br %ok, pre, zero
zero:
    ret 0
pre:
    jmp loop(0, 0)
loop (%i: i32, %acc: i32):
    %m = mul.i32 %i, %stride
    %sh1 = shl.i32 %m, 2
    %sh2 = shl.i32 %m, 3
    %qa = ptr_add.i32 %pa, %sh1
    %qb = ptr_add.i32 %pb, %sh2
    %va = load.i32 %qa, align 4
    %vb = load.i32 %qb, align 4
    %t0 = add.i32 %acc, %va
    %t1 = add.i32 %t0, %vb
    ; Extra non-SR use of %sh2 keeps %sh2 live, so %m MUST remain live too!
    %t2 = add.i32 %t1, %sh2
    %ni = add.i32 %i, 1
    %c = cmp_lt_s.i32 %ni, %n
    br %c, loop(%ni, %t2), done(%t2)
done (%res: i32):
    ret %res
.endproc

; 4b. Loop SR with shared shl(mul(iv, stride), 2) used by two SR ptr_adds AND extra non-SR use of mul.
.proc @i386_sr_shared_shl_mul_escape (%pa: ptr, %pb: ptr, %stride: i32, %n: i32) : i32, cc "c", nounwind, noinline
entry:
    %ok = cmp_gt_s.i32 %n, 0
    br %ok, pre, zero
zero:
    ret 0
pre:
    jmp loop(0, 0)
loop (%i: i32, %acc: i32):
    %m = mul.i32 %i, %stride
    %sh = shl.i32 %m, 2
    %qa = ptr_add.i32 %pa, %sh
    %qb = ptr_add.i32 %pb, %sh
    %va = load.i32 %qa, align 4
    %vb = load.i32 %qb, align 4
    %t0 = add.i32 %acc, %va
    %t1 = add.i32 %t0, %vb
    ; Extra non-SR use of %m directly (val_uses[%m] == 2: %sh and this add).
    %t2 = add.i32 %t1, %m
    %ni = add.i32 %i, 1
    %c = cmp_lt_s.i32 %ni, %n
    br %c, loop(%ni, %t2), done(%t2)
done (%res: i32):
    ret %res
.endproc

; 4c. Loop with a 1-instruction latch trampoline that has 2 predecessors (must not be treated as sole backedge).
.proc @i386_sr_shared_tramp (%pa: ptr, %n: i32, %flag: i32) : i32, cc "c", nounwind, noinline
entry:
    %ok = cmp_gt_s.i32 %n, 0
    br %ok, chk, zero
zero:
    ret 0
chk:
    %f = cmp_ne.i32 %flag, 0
    br %f, pre, alt_entry
pre:
    jmp loop(0, 0)
alt_entry:
    ; Jump directly to tramp (making pred_cnt[tramp] == 2!).
    jmp tramp
loop (%i: i32, %acc: i32):
    %off = shl.i32 %i, 2
    %q = ptr_add.i32 %pa, %off
    %v = load.i32 %q, align 4
    %acc2 = add.i32 %acc, %v
    %ni = add.i32 %i, 1
    %c = cmp_lt_s.i32 %ni, %n
    br %c, tramp, done(%acc2)
tramp:
    ; Shared trampoline passing constant (1, 100) to loop -> only runs once if flag==0.
    jmp loop(1, 100)
done (%res: i32):
    ret %res
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %cell = alloca i32, align 4
    store.i32 40, %cell, align 4 [volatile]
    %r1 = call @i386_volatile_rmw(%cell)
    ; v2 = 25 + 7 = 32; p2 = 40 + 3 = 43; sum = 75
    %ok1 = cmp_eq.i32 %r1, 75
    br %ok1, t2, f1

t2:
    ; 0x11223344 at +0, 0x55667788 at +2 -> +0 holds 0x77883344 (little endian)
    ; Next: 0x11223344 at +0 -> +2 holds 0x55661122 (bytes 2..3=0x1122, bytes 4..5=0x5566)
    ; Next: 0x13572468 at +0 -> +0 holds 0x13572468
    ; xor: 0x77883344 ^ 0x55661122 ^ 0x13572468 = 0x31B9060E
    %r2 = call @i386_overlap_stlf(0x11223344, 0x55667788, 0x13572468)
    %ok2 = cmp_eq.i32 %r2, 0x31B9060E
    br %ok2, t3, f2

t3:
    %r3 = call @i386_cl_shift_pressure(3, 100, -64, 5, 2, 1)
    ; s1 = 3<<3 = 24; s2 = 100>>(100&31=4) = 6; s3 = -64>>0 = -64
    ; s4 = 5<<2 = 20; s5 = 2>>1 = 1; s6 = 1>>3 = 0
    ; sum_s = 24+6-64+20+1+0 = -13; sum_args = 3+100-64+5+2+1 = 47; total = 34
    %ok3 = cmp_eq.i32 %r3, 34
    br %ok3, t4, f3

t4:
    %a = addr @arr_a
    %b = addr @arr_b
    ; stride=2, n=3 -> i=0: m=0, sh1=0, sh2=0, va=3, vb=1 -> 4
    ; i=1: m=2, sh1=8 (arr_a[2]=7), sh2=16 (arr_b[4]=5), +16 -> 28
    ; i=2: m=4, sh1=16 (arr_a[4]=13), sh2=32 (arr_b[8]=9), +32 -> 54
    ; total = 4 + 28 + 54 = 86
    %r4 = call @i386_sr_shared_mul_partial(%a, %b, 2, 3)
    %ok4 = cmp_eq.i32 %r4, 86
    br %ok4, t5, f4

t5:
    ; stride=3, n=4 -> i=0: arr_a[0]+arr_b[0]+0 = 3+1+0 = 4
    ; i=1: arr_a[3]+arr_b[3]+3 = 11+4+3 = 18
    ; i=2: arr_a[6]+arr_b[6]+6 = 19+7+6 = 32
    ; i=3: arr_a[9]+arr_b[9]+9 = 31+10+9 = 50
    ; total = 4 + 18 + 32 + 50 = 104
    %r5 = call @i386_sr_shared_shl_mul_escape(%a, %b, 3, 4)
    %ok5 = cmp_eq.i32 %r5, 104
    br %ok5, t6, f5

t6:
    ; n=2, flag=0 -> jumps to tramp -> loop(1, 100) -> loads arr_a[1]=5 -> acc2=105, ni=2 >= 2 -> returns 105
    %r6 = call @i386_sr_shared_tramp(%a, 2, 0)
    %ok6 = cmp_eq.i32 %r6, 105
    br %ok6, pass, f6

f1:
    ret 1
f2:
    ret 2
f3:
    ret 3
f4:
    ret 4
f5:
    ret 5
f6:
    ret 6
pass:
    ret 0
.endproc
