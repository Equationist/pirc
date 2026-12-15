; OPT_LEVEL: -O2
; EXPECT_RET: 42
; Regression: LIR interpreter must allocate a writable stack copy for
; abi_byval_size > 0 parameters so callees can safely mutate byval structs
; passed from .rodata without faulting or corrupting caller memory.
.target "x86_64-unknown-linux-gnu"

.rodata @ro_s, align 8
    .i64 40
    .i64 0
    .i64 0
.enddata

.proc @mutate_byval (%p: ptr byval_size 24 byval_align 8) : i32, cc "c", noinline
entry:
    %orig = load.i64 %p, align 8
    store.i64 2, %p, align 8
    %mut = load.i64 %p, align 8
    %sum = add.i64 %orig, %mut
    %res = trunc.i32 %sum
    ret %res
.endproc

.proc export @main () : i32, cc "c"
entry:
    %r = call @mutate_byval(@ro_s byval_size 24 byval_align 8)
    %chk = load.i64 @ro_s, align 8
    %diff64 = sub.i64 %chk, 40
    %diff32 = trunc.i32 %diff64
    %out = add.i32 %r, %diff32
    ret %out
.endproc
