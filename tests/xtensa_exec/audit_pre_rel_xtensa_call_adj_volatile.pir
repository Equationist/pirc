; Pre-release regression test for Xtensa:
;   1. 7/8-argument call (outgoing stack args) BEFORE alloca_dyn
;   2. 7-argument call with stacksave + stackrestore (no alloca_dyn)
;   3. Volatile stack load/store (must not be STLF-forwarded/eliminated or reordered)

.target "xtensa-unknown-elf"

.proc @sum8 (%a0: i32, %a1: i32, %a2: i32, %a3: i32, %a4: i32, %a5: i32, %a6: i32, %a7: i32) : i32, cc "c", nounwind, noinline
entry:
    %s0 = add.i32 %a0, %a1
    %s1 = add.i32 %a2, %a3
    %s2 = add.i32 %a4, %a5
    %s3 = add.i32 %a6, %a7
    %t0 = add.i32 %s0, %s1
    %t1 = add.i32 %s2, %s3
    %r  = add.i32 %t0, %t1
    ret %r
.endproc

.proc @call_before_alloca_dyn (%n: i32) : i32, cc "c", nounwind, noinline
entry:
    ; Call with 8 args BEFORE alloca_dyn appears in the function!
    %early = call @sum8(10, 20, 30, 40, 50, 60, 70, 80)
    %sp = stacksave
    %sz = shl.i32 %n, 2
    %buf = alloca_dyn %sz, align 16
    store.i32 %early, %buf, align 4
    %late = call @sum8(1, 2, 3, 4, 5, 6, 7, 8)
    %v = load.i32 %buf, align 4
    stackrestore %sp
    %res = add.i32 %v, %late
    ret %res
.endproc

.proc @call_with_stackrestore (%x: i32) : i32, cc "c", nounwind, noinline
entry:
    %sp = stacksave
    %r = call @sum8(%x, 2, 3, 4, 5, 6, 7, 8)
    stackrestore %sp
    ret %r
.endproc

.proc @volatile_stack_rw (%x: i32) : i32, cc "c", nounwind, noinline
entry:
    %slot = alloca i32, align 4
    store.i32 %x, %slot, align 4 [volatile]
    %v1 = load.i32 %slot, align 4 [volatile]
    %x2 = add.i32 %v1, 13
    store.i32 %x2, %slot, align 4 [volatile]
    %v2 = load.i32 %slot, align 4 [volatile]
    ret %v2
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    ; early = 360, late = 36 => 396
    %r1 = call @call_before_alloca_dyn(4)
    %ok1 = cmp_eq.i32 %r1, 396
    br %ok1, chk2, fail1
chk2:
    ; 1 + 2 + 3 + 4 + 5 + 6 + 7 + 8 = 36
    %r2 = call @call_with_stackrestore(1)
    %ok2 = cmp_eq.i32 %r2, 36
    br %ok2, chk3, fail2
chk3:
    %r3 = call @volatile_stack_rw(29)
    %ok3 = cmp_eq.i32 %r3, 42
    br %ok3, ok, fail3
ok:
    ret 0
fail1:
    ret 1
fail2:
    ret 2
fail3:
    ret 3
.endproc
