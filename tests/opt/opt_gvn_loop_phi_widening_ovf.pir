; OPT_LEVEL: -O2
; EXPECT_RET: 0
; EXPECT_LIR_FORBIDS: call @trap_elim
; EXPECT_LIR_CONTAINS: call @trap_keep
; Regression test: sound loop-header block-parameter interval fixed-point with
; per-bound widening, CMP_EQ/CMP_NE endpoint tightening, and write-only capture-frame DSE.
;  1. Nested-loop branched saturating counter (Count /= -1 && Count /= INT64_MAX) proves
;     Count in [-1, INT64_MAX], folding add_ovf_s.i64 overflow flag and all < -1 checks to 0,
;     so DCE deletes the dead instrumentation counter completely.
;  2. If-converted select saturating counter proves [-1, INT64_MAX] via CMP_EQ/CMP_NE
;     endpoint tightening on select arms and folds < -1 checks to 0 while returning exact count.
;  3. Write-only non-escaping capture frame stores (&flag) are eliminated by DSE, unblocking
;     constant-1 forwarding of the elaboration flag into the inner loop.
;  4. Negative soundness: a counter missing the != INT64_MAX guard CAN overflow at INT64_MAX,
;     so its add_ovf_s trap (call @trap_keep) MUST NOT be eliminated.

.target "aarch64-apple-darwin"

.proc extern @trap_elim () : void, cc "c", noreturn
.proc extern @trap_keep () : void, cc "c", noreturn

; 1. Branched saturating counter across nested loops (dead counter -> vanishes completely).
.proc @saturating_counter_branched (%outer_n: i32, %inner_n: i32) : i32, cc "c", noinline
entry:
    jmp outer(0, 0, 0)
outer (%i: i32, %acc: i32, %cnt_o: i64):
    %oc = cmp_lt_s.i32 %i, %outer_n
    br %oc, inner_init, done
inner_init:
    jmp inner(0, %acc, %cnt_o)
inner (%j: i32, %acc_i: i32, %cnt: i64):
    %ic = cmp_lt_s.i32 %j, %inner_n
    br %ic, body, outer_next
body:
    ; Check #1 (copy-in): Count < -1
    %lt1 = cmp_lt_s.i64 %cnt, -1
    br %lt1, fail, chk_ne_m1
chk_ne_m1:
    %ne_m1 = cmp_ne.i64 %cnt, -1
    br %ne_m1, chk_max, after_upd(%cnt)
chk_max:
    %is_max = cmp_eq.i64 %cnt, 9223372036854775807
    br %is_max, sat_m1, do_inc
sat_m1:
    jmp after_upd(-1)
do_inc:
    ; Check #2: add_ovf_s on [0, INT64_MAX - 1] cannot overflow!
    %cnt1, %ov = add_ovf_s.i64 %cnt, 1
    br %ov, fail, chk_lt2
chk_lt2:
    ; Check #3: Count_next < -1
    %lt2 = cmp_lt_s.i64 %cnt1, -1
    br %lt2, fail, to_after
to_after:
    jmp after_upd(%cnt1)
after_upd (%cnt_n: i64):
    ; Check #4 (copy-out): Count < -1
    %lt3 = cmp_lt_s.i64 %cnt_n, -1
    br %lt3, fail, step
step:
    %acc_n = add.i32 %acc_i, 1
    %jn = add.i32 %j, 1
    jmp inner(%jn, %acc_n, %cnt_n)
outer_next:
    %in = add.i32 %i, 1
    jmp outer(%in, %acc_i, %cnt)
fail:
    call @trap_elim()
    unreachable
done:
    %lt_end = cmp_lt_s.i64 %cnt_o, -1
    br %lt_end, fail, ret_ok
ret_ok:
    ret %acc
.endproc

; 2. If-converted select saturating counter (live result verified by @main).
.proc @saturating_counter_select (%n: i32) : i64, cc "c", noinline
entry:
    jmp lp(0, 0)
lp (%i: i32, %c: i64):
    %lt_in = cmp_lt_s.i64 %c, -1
    br %lt_in, fail, chk_cond
chk_cond:
    %go = cmp_lt_s.i32 %i, %n
    br %go, body, done
body:
    %ne_m1  = cmp_ne.i64 %c, -1
    %ne_max = cmp_ne.i64 %c, 9223372036854775807
    %inc    = add.i64 %c, 1
    %s1     = select.i64 %ne_max, %inc, -1
    %s2     = select.i64 %ne_m1, %s1, %c
    %lt_out = cmp_lt_s.i64 %s2, -1
    br %lt_out, fail, next
next:
    %ni = add.i32 %i, 1
    jmp lp(%ni, %s2)
fail:
    call @trap_elim()
    unreachable
done:
    ret %c
.endproc

; 3. Write-only non-escaping capture frame storing &flag unblocks constant-1 forwarding.
.proc @writeonly_capture_frame_unblocks_flag (%n: i32) : i32, cc "c", noinline
entry:
    %frame = alloca.ptr 680, align 8
    %flag  = alloca.ptr 1, align 1
    store.ptr 0, %frame, align 8
    store.i8 0, %flag, align 1
    %slot = ptr_add.i64 %frame, 128 [inbounds]
    store.ptr %flag, %slot, align 8
    %bad_init = cmp_lt_s.i32 %n, 0
    br %bad_init, early_ret, elab_ok
early_ret:
    ret -1
elab_ok:
    store.i8 1, %flag, align 1
    jmp lp(0, 0)
lp (%i: i32, %sum: i32):
    %go = cmp_lt_s.i32 %i, %n
    br %go, body, done
body:
    %fv = load.i8 %flag, align 1
    %fz = cmp_eq.i8 %fv, 0
    br %fz, fail, ok
ok:
    %nsum = add.i32 %sum, %i
    %ni   = add.i32 %i, 1
    jmp lp(%ni, %nsum)
fail:
    call @trap_elim()
    unreachable
done:
    ret %sum
.endproc

; 4. Negative soundness test: missing != INT64_MAX guard CAN overflow -> MUST keep trap_keep!
.proc @unguarded_overflow_must_keep (%n: i32) : i64, cc "c", noinline
entry:
    jmp lp(0, 0)
lp (%i: i32, %c: i64):
    %go = cmp_lt_s.i32 %i, %n
    br %go, body, done
body:
    %ne_m1 = cmp_ne.i64 %c, -1
    br %ne_m1, do_inc, after(%c)
do_inc:
    %c1, %ov = add_ovf_s.i64 %c, 1
    br %ov, fail, ok_inc
ok_inc:
    jmp after(%c1)
after (%cn: i64):
    %ni = add.i32 %i, 1
    jmp lp(%ni, %cn)
fail:
    call @trap_keep()
    unreachable
done:
    ret %c
.endproc

.proc export @main () : i32, cc "c"
entry:
    %r1 = call @saturating_counter_branched(4, 5)
    %r2 = call @saturating_counter_select(7)
    %r3 = call @writeonly_capture_frame_unblocks_flag(5)
    %r4 = call @unguarded_overflow_must_keep(6)
    %ok1 = cmp_eq.i32 %r1, 20
    %ok2 = cmp_eq.i64 %r2, 7
    %ok3 = cmp_eq.i32 %r3, 10
    %ok4 = cmp_eq.i64 %r4, 6
    %o12 = and.i8 %ok1, %ok2
    %o34 = and.i8 %ok3, %ok4
    %all = and.i8 %o12, %o34
    %rv  = select.i32 %all, 0, 1
    ret %rv
.endproc
