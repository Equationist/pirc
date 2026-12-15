.target "x86_64-unknown-linux-gnu"

.data @g_lock, i32, align 4
    .i32 0
.enddata
.tls @t_tid, i64, align 8
    .i64 0
.enddata

.proc export @cas_inc (%p: ptr) : i32
entry:
    %cur = atomic_load.i32 %p [acquire]
    jmp retry(%cur)
retry (%exp: i32):
    %next = add.i32 %exp, 1
    %old, %ok = atomic_cmpxchg.i32 %p, %exp, %next [acq_rel, acquire]
    br %ok, done(%old), retry(%old)
done (%prev: i32):
    %added = atomic_rmw.add.i32 %p, 2 [seq_cst]
    atomic_store.i32 %added, %p [release]
    fence [seq_cst]
    ret %prev
.endproc
