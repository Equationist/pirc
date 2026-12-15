; OPT_LEVEL: -O2
; EXPECT_LIR_CONTAINS: call @read_byval
; EXPECT_RET: 0
; Regression test: inline_find_or_declare_memcpy must NOT collide with a global
; named @memcpy (or weak/ABI-mismatched extern @memcpy) and fail verification.

.target "x86_64-apple-darwin"

.data @memcpy, i32, align 4
    .i32 42
.enddata

.proc @read_byval (%p: ptr byval_size 16 byval_align 8) : i32, cc "c", inline
entry:
    %v = load.i32 %p, align 4
    ret %v
.endproc

.proc export @main () : i32, cc "c"
entry:
    %s = alloca.ptr 16, align 8
    store.i32 10, %s, align 4
    %a = call @read_byval(%s byval_size 16 byval_align 8)
    %gp = addr @memcpy
    %b = load.i32 %gp, align 4
    %sum = add.i32 %a, %b
    %ok = cmp_eq.i32 %sum, 52
    %ret = select.i32 %ok, 0, 1
    ret %ret
.endproc
