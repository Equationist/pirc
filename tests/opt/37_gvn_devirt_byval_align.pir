; OPT_LEVEL: -O2
; EXPECT_RET: 42
; EXPECT_LIR_CONTAINS: call_indirect
; EXPECT_LIR_FORBIDS: call @callee
; Regression (R2 BUG-3): GVN call_indirect devirtualization must check
; abi_byval_align, abi_group_words, and full cabi_ret compatibility.

.target "x86_64-unknown-linux-gnu"

.sig @s1 (ptr byval_size 16 byval_align 8) : i32, cc "c"

.proc export @callee (%p: ptr byval_size 16 byval_align 4) : i32, cc "c", noinline
entry:
    %v = load.i32 %p, align 4
    ret %v
.endproc

.proc export @main () : i32
entry:
    %buf = alloca.ptr 16, align 8
    store.i32 42, %buf, align 4
    %fp = addr @callee
    %r = call_indirect @s1, %fp(%buf byval_size 16 byval_align 8)
    ret %r
.endproc
