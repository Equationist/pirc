; EXPECT_KIND: ub
; Regression for R2-L5: tailcall_indirect must enforce indirect-call signature/arity UB checks.
.target "aarch64-apple-darwin"

.sig @s1 (i32) : i32

.proc @two (%a: i32, %b: i32) : i32
entry:
    %s = add.i32 %a, %b
    ret %s
.endproc

.proc @tramp (%fp: ptr) : i32
entry:
    tailcall_indirect @s1, %fp(5)
.endproc

.proc export @main () : i32
entry:
    %fp = addr @two
    %r = call @tramp(%fp)
    ret %r
.endproc
