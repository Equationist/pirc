; OPT_LEVEL: -O2
; EXPECT_RET: 0
; EXPECT_LIR_CONTAINS: call @__pir_setjmp
; EXPECT_HOIST_BEFORE: lp @__pir_setjmp
; Regression test: shadow-stack setjmp region coalescing:
;  1. Multiple throwing invokes in a loop sharing the exact same unwind landing pad
;     coalesce into ONE __pir_setjmp hoisted out of the loop (zero setjmp inside loop).
;  2. Local variable modified across loop iterations before a throw is properly
;     preserved across longjmp and observed accurately in the catch handler.
;  3. Soundness: a throwing non-invoke call between two invokes is NOT absorbed into
;     the local catch handler and still unwinds cleanly to the outer caller.

.target "aarch64-apple-darwin"

.rodata @exc_a, align 8
    .i64 0x1111
.enddata

.rodata @exc_b, align 8
    .i64 0x2222
.enddata

.proc @maybe_throw (%x: i32, %tag: ptr) : i32, cc "c", noinline
entry:
    %neg = cmp_lt_s.i32 %x, 0
    br %neg, do_throw, ok
do_throw:
    resume %tag
ok:
    %r = add.i32 %x, 1
    ret %r
.endproc

.proc @cleanup_mark (%m: i32) : i32, cc "c", noinline, nounwind
entry:
    %r = add.i32 %m, 100
    ret %r
.endproc

; Loop with 3 throwing invokes all targeting lpad(exn) -> coalesced to ONE setjmp in entry!
.proc @loop_coalesce (%n: i32, %fail_at: i32) : i32, cc "c", noinline
entry:
    %acc_slot = alloca.ptr 4, align 4
    store.i32 0, %acc_slot, align 4
    %mark = add.i32 %n, 7
    %ta = addr @exc_a
    jmp lp(0)
lp (%i: i32):
    %done = cmp_ge_s.i32 %i, %n
    br %done, exit_ok, body
body:
    %is_f = cmp_eq.i32 %i, %fail_at
    %arg0 = select.i32 %is_f, -1, %i
    invoke @maybe_throw(%arg0, %ta), then ok1(ret), unwind lpad(exn)
ok1 (%r1: i32):
    %cur0 = load.i32 %acc_slot, align 4
    %cur1 = add.i32 %cur0, %r1
    store.i32 %cur1, %acc_slot, align 4
    invoke @maybe_throw(%r1, %ta), then ok2(ret), unwind lpad(exn)
ok2 (%r2: i32):
    invoke @maybe_throw(%r2, %ta), then ok3(ret), unwind lpad(exn)
ok3 (%r3: i32):
    %cur2 = load.i32 %acc_slot, align 4
    %cur3 = add.i32 %cur2, %r3
    store.i32 %cur3, %acc_slot, align 4
    %ni = add.i32 %i, 1
    jmp lp(%ni)
exit_ok:
    %res = load.i32 %acc_slot, align 4
    ret %res
lpad (%e: ptr):
    %cm = call @cleanup_mark(%mark)
    %saved = load.i32 %acc_slot, align 4
    %eq = cmp_eq.ptr %e, %ta
    %tot = add.i32 %cm, %saved
    %out = select.i32 %eq, %tot, -999
    ret %out
.endproc

; Soundness: throwing non-invoke call between two invokes MUST bypass inner_lpad!
.proc @inner_mixed (%x: i32) : i32, cc "c", noinline
entry:
    %ta = addr @exc_a
    %tb = addr @exc_b
    invoke @maybe_throw(1, %ta), then mid(ret), unwind inner_lpad(exn)
mid (%a: i32):
    ; Non-invoke throwing call: if %x < 0, must NOT be caught by inner_lpad!
    %b = call @maybe_throw(%x, %tb)
    invoke @maybe_throw(%b, %ta), then done(ret), unwind inner_lpad(exn)
done (%c: i32):
    %s = add.i32 %a, %c
    ret %s
inner_lpad (%e: ptr):
    ret -555
.endproc

.proc @outer_catch (%x: i32) : i32, cc "c", noinline
entry:
    %tb = addr @exc_b
    invoke @inner_mixed(%x), then ok(ret), unwind outer_lpad(exn)
ok (%v: i32):
    ret %v
outer_lpad (%e: ptr):
    %eq = cmp_eq.ptr %e, %tb
    %r = select.i32 %eq, 777, -888
    ret %r
.endproc

.proc export @main () : i32, cc "c"
entry:
    ; 1. Non-throwing loop: i=0: r1=1, r3=3 (+4); i=1: r1=2, r3=4 (+6); i=2: r1=3, r3=5 (+8) => 18
    %v1 = call @loop_coalesce(3, 99)
    ; 2. Throwing on i=2: acc_slot has 4+6=10, mark=3+7=10, cleanup_mark(10)=110 => 120
    %v2 = call @loop_coalesce(3, 2)
    ; 3. Non-invoke call throws @exc_b past inner_lpad to outer_lpad => 777
    %v3 = call @outer_catch(-1)
    ; 4. Normal path through inner_mixed(4): a=2, b=5, c=6 => 8
    %v4 = call @outer_catch(4)

    %ok1 = cmp_eq.i32 %v1, 18
    %ok2 = cmp_eq.i32 %v2, 120
    %ok3 = cmp_eq.i32 %v3, 777
    %ok4 = cmp_eq.i32 %v4, 8
    %a12 = and.i8 %ok1, %ok2
    %a34 = and.i8 %ok3, %ok4
    %all = and.i8 %a12, %a34
    %rv = select.i32 %all, 0, 1
    ret %rv
.endproc
