; OPT_LEVEL: -O2
; EXPECT_RET: 42
; EXPECT_LIR_FORBIDS: const.v4i32
; Regression (R3 Bug 1): DSE store-to-load forwarding of vector undef must
; materialize via splat.v4i32 undef, never illegal const.v4i32 undef.

.proc @helper (%p: ptr, %c: i8) : i32, noinline
entry:
    store.v4i32 undef.v4i32, %p, align 16
    %x = load.v4i32 %p, align 16
    %e = extract.v4i32 %x, 0
    %r = select.i32 %c, 42, %e
    ret %r
.endproc

.proc export @main () : i32
entry:
    %p = alloca.ptr 16, align 16
    %r = call @helper(%p, 1)
    ret %r
.endproc
