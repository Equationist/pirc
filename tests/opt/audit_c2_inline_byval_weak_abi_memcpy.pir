; OPT_LEVEL: -O2
; EXPECT_LIR_CONTAINS: call @read_byval
; EXPECT_RET: 0
; Regression test: inline_find_or_declare_memcpy must reject predeclared weak extern
; @memcpy or @memcpy carrying non-default lowered param ABI metadata (force_stack).

.target "x86_64-apple-darwin"

.proc weak extern @memcpy (%d: ptr, %s: ptr, %n: i64 force_stack) : ptr, cc "c"

.proc @read_byval (%p: ptr byval_size 16 byval_align 8) : i32, cc "c", inline
entry:
    %v = load.i32 %p, align 4
    ret %v
.endproc

.proc export @main () : i32, cc "c"
entry:
    %s = alloca.ptr 16, align 8
    store.i32 99, %s, align 4
    %r = call @read_byval(%s byval_size 16 byval_align 8)
    %ok = cmp_eq.i32 %r, 99
    %ret = select.i32 %ok, 0, 1
    ret %ret
.endproc
