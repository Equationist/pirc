; OPT_LEVEL: -O3
; EXPECT_RET: 0
; EXPECT_LIR_FORBIDS: call @sort_wrapper
; EXPECT_LIR_FORBIDS: call @sort_dispatch
; EXPECT_LIR_FORBIDS: call @algo_fast
; Regression test: cold-block-adjusted inliner cost, constant-selector switch pruning,
; and dead write-only out-parameter specialization (Ada Sort_Utilities pattern).
; All three layers (sort_wrapper -> sort_dispatch -> algo_fast) inline into run_bench,
; folding the 6-way switch and eliminating the dead i64 instrumentation counter.

.target "aarch64-apple-darwin"

.proc extern @abort_trap () : void, cc "c", noreturn

; Callee with multiple cold bounds/overflow trap blocks AND dead i64 instrumentation
; stored to write-only out-param %out_cnt.
.proc @algo_fast (%arr: ptr, %n: i32, %out_cnt: ptr) : i32, cc "internal"
entry:
    %bad_n = cmp_lt_s.i32 %n, 0
    br %bad_n, chk0, lp(0, 0, 0)
chk0:
    call @abort_trap()
    unreachable
lp (%i: i32, %acc: i32, %cnt: i64):
    %done = cmp_ge_s.i32 %i, %n
    br %done, exit_blk, body
body:
    %oob0 = cmp_lt_s.i32 %i, 0
    br %oob0, chk1, ok1
chk1:
    call @abort_trap()
    unreachable
ok1:
    %oob1 = cmp_ge_s.i32 %i, 16
    br %oob1, chk2, ok2
chk2:
    call @abort_trap()
    unreachable
ok2:
    %i64 = sext.i64 %i
    %off = shl.i64 %i64, 2
    %p = ptr_add.i64 %arr, %off
    %v = load.i32 %p, align 4
    %nacc = add.i32 %acc, %v
    %ncnt = add.i64 %cnt, 1
    %ni = add.i32 %i, 1
    jmp lp(%ni, %nacc, %ncnt)
exit_blk:
    store.i64 %cnt, %out_cnt, align 8
    ret %acc
.endproc

.proc @algo_slow1 (%arr: ptr, %n: i32, %out_cnt: ptr) : i32, cc "internal", noinline
entry:
    store.i64 1, %out_cnt, align 8
    ret 11
.endproc

.proc @algo_slow2 (%arr: ptr, %n: i32, %out_cnt: ptr) : i32, cc "internal", noinline
entry:
    store.i64 2, %out_cnt, align 8
    ret 22
.endproc

.proc @algo_slow3 (%arr: ptr, %n: i32, %out_cnt: ptr) : i32, cc "internal", noinline
entry:
    store.i64 3, %out_cnt, align 8
    ret 33
.endproc

.proc @algo_slow4 (%arr: ptr, %n: i32, %out_cnt: ptr) : i32, cc "internal", noinline
entry:
    store.i64 4, %out_cnt, align 8
    ret 44
.endproc

.proc @algo_slow5 (%arr: ptr, %n: i32, %out_cnt: ptr) : i32, cc "internal", noinline
entry:
    store.i64 5, %out_cnt, align 8
    ret 55
.endproc

; 6-way parameter-switch dispatcher: bottom-up inlining must not bloat it with all arms,
; and constant selector pruning must see only 1 surviving call when called with algo=0.
.proc @sort_dispatch (%arr: ptr, %n: i32, %out_cnt: ptr, %algo: i32) : i32, cc "internal"
entry:
    switch.i32 %algo, def_arm
      .case 0, c0
      .case 1, c1
      .case 2, c2
      .case 3, c3
      .case 4, c4
      .case 5, c5
    .endswitch
c0:
    %r0 = call @algo_fast(%arr, %n, %out_cnt)
    ret %r0
c1:
    %r1 = call @algo_slow1(%arr, %n, %out_cnt)
    ret %r1
c2:
    %r2 = call @algo_slow2(%arr, %n, %out_cnt)
    ret %r2
c3:
    %r3 = call @algo_slow3(%arr, %n, %out_cnt)
    ret %r3
c4:
    %r4 = call @algo_slow4(%arr, %n, %out_cnt)
    ret %r4
c5:
    %r5 = call @algo_slow5(%arr, %n, %out_cnt)
    ret %r5
def_arm:
    ret -1
.endproc

; 2-arg wrapper allocating a dead write-only out-param dummy counter.
.proc @sort_wrapper (%arr: ptr, %n: i32, %algo: i32) : i32, cc "internal"
entry:
    %dummy = alloca.ptr 8, align 8
    %r = call @sort_dispatch(%arr, %n, %dummy, %algo)
    ret %r
.endproc

.proc @run_bench (%n: i32) : i32, cc "c", noinline
entry:
    %buf = alloca.ptr 64, align 4
    jmp init(0)
init (%i: i32):
    %d = cmp_ge_s.i32 %i, 4
    br %d, go, init_b
init_b:
    %i64 = sext.i64 %i
    %off = shl.i64 %i64, 2
    %p = ptr_add.i64 %buf, %off
    %v = add.i32 %i, 10
    store.i32 %v, %p, align 4
    %ni = add.i32 %i, 1
    jmp init(%ni)
go:
    %r = call @sort_wrapper(%buf, %n, 0)
    ret %r
.endproc

.proc export @main () : i32, cc "c"
entry:
    ; 10 + 11 + 12 + 13 = 46
    %r = call @run_bench(4)
    %ok = cmp_eq.i32 %r, 46
    %rv = select.i32 %ok, 0, 1
    ret %rv
.endproc
