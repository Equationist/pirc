; MODE: HIR
; EXPECT_RET: 83
.target "aarch64-apple-darwin"

.data @g_cleanup, i32, align 4
    .i32 0
.enddata
.data @g_payload, i32, align 4
    .i32 50
.enddata

.proc @leaf_throw () : i32
entry:
    %p = addr @g_payload
    resume %p
.endproc

.proc @middle_frame () : i32
entry:
    invoke @leaf_throw(), then ok(ret), unwind cleanup(exn)
ok (%v: i32):
    ret %v
cleanup (%e: ptr):
    %cp = addr @g_cleanup
    %cur = load.i32 %cp, align 4
    %next = add.i32 %cur, 1
    store.i32 %next, %cp, align 4
    resume %e
.endproc

.proc export @main () : i32, cc "c"
entry:
    invoke @middle_frame(), then unreachable_ok(ret), unwind handle(exn)
unreachable_ok (%v: i32):
    trap
handle (%e: ptr):
    %cp = addr @g_cleanup
    %cleanups = load.i32 %cp, align 4
    %c_ok = cmp_eq.i32 %cleanups, 1
    br %c_ok, done(%e), fail
done (%exn: ptr):
    %val = load.i32 %exn, align 4
    %res = add.i32 %val, 33
    ret %res
fail:
    trap
.endproc
