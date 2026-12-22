.target "thumbv6m-none-eabi"

; Phase 6B Thumb-1 test:
;   Exercises declarative secondary high-register spill pool (r8..r10) under high
;   register pressure across loops, pointer load+store in high regs, RMW ops, and
;   callee-saved preservation across non-inlined function calls.

.proc @clobber_lo (%a: i32, %b: i32, %c: i32, %d: i32) : i32, nounwind, noinline
entry:
    %t0 = xor.i32 %a, %b
    %t1 = add.i32 %c, %d
    %t2 = shl.i32 %t0, 3
    %t3 = shr.i32 %t1, 2
    %r = xor.i32 %t2, %t3
    ret %r
.endproc

; 11 live values across a loop + pointer load/store + call: forces promotion to r8..r10!
.proc @high_pressure_loop (%p: ptr, %n: i32) : i32, nounwind, noinline
entry:
    %k0 = load.i32 %p, align 4
    %p1 = ptr_add.i32 %p, 4
    %k1 = load.i32 %p1, align 4
    %p2 = ptr_add.i32 %p, 8
    %k2 = load.i32 %p2, align 4
    %p3 = ptr_add.i32 %p, 12
    %k3 = load.i32 %p3, align 4
    jmp loop(0, %k0, %k1, %k2, %k3, 17, 31, 47, 73)
loop (%i: i32, %a0: i32, %a1: i32, %a2: i32, %a3: i32, %b0: i32, %b1: i32, %b2: i32, %b3: i32):
    %done = cmp_ge_s.i32 %i, %n
    br %done, exit, body
body:
    ; Load from pointer %p, update, and store back to %p (exercises pointer in high reg!)
    %cur = load.i32 %p, align 4
    %c0 = call @clobber_lo(%a0, %a1, %a2, %a3)
    %na0 = add.i32 %a0, %b0
    %na1 = xor.i32 %a1, %b1
    %na2 = add.i32 %a2, %b2
    %na3 = xor.i32 %a3, %b3
    %nb0 = add.i32 %b0, %c0
    %nb1 = xor.i32 %b1, %cur
    %nb2 = add.i32 %b2, 5
    %nb3 = add.i32 %b3, %i
    %upd = xor.i32 %cur, %na0
    store.i32 %upd, %p, align 4
    %i2 = add.i32 %i, 1
    jmp loop(%i2, %na0, %na1, %na2, %na3, %nb0, %nb1, %nb2, %nb3)
exit:
    %s0 = add.i32 %a0, %a1
    %s1 = xor.i32 %a2, %a3
    %s2 = add.i32 %b0, %b1
    %s3 = xor.i32 %b2, %b3
    %t0 = xor.i32 %s0, %s1
    %t1 = add.i32 %s2, %s3
    %final = load.i32 %p, align 4
    %r0 = xor.i32 %t0, %t1
    %r1 = xor.i32 %r0, %final
    ret %r1
.endproc

.proc export @main () : i32
entry:
    %buf = alloca.ptr 16, align 4
    store.i32 101, %buf, align 4
    %p1 = ptr_add.i32 %buf, 4
    store.i32 203, %p1, align 4
    %p2 = ptr_add.i32 %buf, 8
    store.i32 307, %p2, align 4
    %p3 = ptr_add.i32 %buf, 12
    store.i32 409, %p3, align 4
    %r = call @high_pressure_loop(%buf, 10)
    %retv = and.i32 %r, 127
    ret %retv
.endproc
