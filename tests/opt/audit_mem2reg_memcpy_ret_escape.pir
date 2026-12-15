; Regression: SROA must not expand memcpy/memmove to integer chunks when the
; destination alloca escapes via the return value of another memcpy/memmove call.
.target "x86_64-unknown-linux-gnu"

.proc extern @memcpy (ptr, ptr, i64) : ptr, cc "c"

.proc @fill_sp (%dst: ptr, %sp: ptr) : void, noinline
entry:
    store.ptr %sp, %dst, align 8
    ret
.endproc

.proc export @main () : i32, cc "c"
entry:
    %sp = stacksave
    %tmp = alloca.ptr 16, align 8
    %src = alloca.ptr 16, align 8
    %dst = alloca.ptr 16, align 8
    store.i64 0, %tmp, align 8
    %p = call @memcpy(%dst, %tmp, 16)
    call @fill_sp(%src, %sp)
    call @memcpy(%dst, %src, 16)
    %rp = load.ptr %p, align 8
    stackrestore %rp
    ret 0
.endproc
