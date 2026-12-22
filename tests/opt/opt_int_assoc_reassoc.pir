; OPT_LEVEL: -O2
; EXPECT_LIR_CONTAINS: %rsum_
; EXPECT_LIR_CONTAINS: add.i32 %t2, %d [trap_s]
; EXPECT_LIR_FORBIDS: add.i32 %u2, %d [unsafe_s]
; EXPECT_RET: 0
; Tests integer associative reduction tree-height reduction for wrapping and
; [unsafe_s] add/mul (and wrapping xor/and/or) chains, clearing [unsafe_s] to
; wrapping PIR_FLAG_NONE on reassociated nodes while verifying that [trap_s]
; chains are NEVER reassociated.

.proc @sum6 (%a: i32, %b: i32, %c: i32, %d: i32, %e: i32, %f: i32) : i32, cc "c", noinline
entry:
    %s1 = add.i32 %a, %b
    %s2 = add.i32 %s1, %c
    %s3 = add.i32 %s2, %d
    %s4 = add.i32 %s3, %e
    %s5 = add.i32 %s4, %f
    ret %s5
.endproc

.proc @xor4 (%a: i32, %b: i32, %c: i32, %d: i32) : i32, cc "c", noinline
entry:
    %x1 = xor.i32 %a, %b
    %x2 = xor.i32 %x1, %c
    %x3 = xor.i32 %x2, %d
    ret %x3
.endproc

.proc @mul4 (%a: i32, %b: i32, %c: i32, %d: i32) : i32, cc "c", noinline
entry:
    %m1 = mul.i32 %a, %b
    %m2 = mul.i32 %m1, %c
    %m3 = mul.i32 %m2, %d
    ret %m3
.endproc

.proc @loop_sum4 (%p: ptr, %n: i32) : i32, cc "c", noinline
entry:
    %ok = cmp_lt_s.i32 0, %n
    br %ok, loop(0, 0), done(0)
loop (%i: i32, %acc: i32):
    %i64 = sext.i64 %i
    %off = shl.i64 %i64, 4
    %base = ptr_add.i64 %p, %off
    %p1 = ptr_add.i64 %base, 4
    %p2 = ptr_add.i64 %base, 8
    %p3 = ptr_add.i64 %base, 12
    %v0 = load.i32 %base, align 4
    %v1 = load.i32 %p1, align 4
    %v2 = load.i32 %p2, align 4
    %v3 = load.i32 %p3, align 4
    %a1 = add.i32 %acc, %v0
    %a2 = add.i32 %a1, %v1
    %a3 = add.i32 %a2, %v2
    %a4 = add.i32 %a3, %v3
    %in = add.i32 %i, 1 [unsafe_s]
    %c  = cmp_lt_s.i32 %in, %n
    br %c, loop(%in, %a4), done(%a4)
done (%res: i32):
    ret %res
.endproc

.proc @trap_chain (%a: i32, %b: i32, %c: i32, %d: i32) : i32, cc "c", noinline
entry:
    %t1 = add.i32 %a, %b [trap_s]
    %t2 = add.i32 %t1, %c [trap_s]
    %t3 = add.i32 %t2, %d [trap_s]
    ret %t3
.endproc

.proc @unsafe_chain (%a: i32, %b: i32, %c: i32, %d: i32) : i32, cc "c", noinline
entry:
    %u1 = add.i32 %a, %b [unsafe_s]
    %u2 = add.i32 %u1, %c [unsafe_s]
    %u3 = add.i32 %u2, %d [unsafe_s]
    ret %u3
.endproc

.proc export @main () : i32, cc "c"
entry:
    %arr = alloca.ptr 32, align 16
    %p0 = ptr_add.i64 %arr, 0
    %p1 = ptr_add.i64 %arr, 4
    %p2 = ptr_add.i64 %arr, 8
    %p3 = ptr_add.i64 %arr, 12
    %p4 = ptr_add.i64 %arr, 16
    %p5 = ptr_add.i64 %arr, 20
    %p6 = ptr_add.i64 %arr, 24
    %p7 = ptr_add.i64 %arr, 28
    store.i32 1, %p0, align 4
    store.i32 2, %p1, align 4
    store.i32 3, %p2, align 4
    store.i32 4, %p3, align 4
    store.i32 5, %p4, align 4
    store.i32 6, %p5, align 4
    store.i32 7, %p6, align 4
    store.i32 8, %p7, align 4

    %r1 = call @sum6(10, 20, 30, 40, 50, 60)
    %r2 = call @xor4(0x11, 0x22, 0x44, 0x88)
    %r3 = call @mul4(2, 3, 5, 7)
    %r4 = call @loop_sum4(%arr, 2)
    ; -10 + INT32_MAX + 5 + 5 = INT32_MAX (no overflow left-to-right; would overflow if (INT32_MAX + 5) grouped!)
    %r5 = call @trap_chain(-10, 2147483647, 5, 5)
    %r6 = call @unsafe_chain(-10, 2147483647, 5, 5)

    %ok1 = cmp_eq.i32 %r1, 210
    %ok2 = cmp_eq.i32 %r2, 0xFF
    %ok3 = cmp_eq.i32 %r3, 210
    %ok4 = cmp_eq.i32 %r4, 36
    %ok5 = cmp_eq.i32 %r5, 2147483647
    %ok6 = cmp_eq.i32 %r6, 2147483647

    %a1 = and.i8 %ok1, %ok2
    %a2 = and.i8 %ok3, %ok4
    %a3 = and.i8 %ok5, %ok6
    %b1 = and.i8 %a1, %a2
    %all = and.i8 %b1, %a3
    %retv = select.i32 %all, 0, 1
    ret %retv
.endproc
