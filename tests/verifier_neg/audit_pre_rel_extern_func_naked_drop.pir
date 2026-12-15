; MODE: HIR
; Malformed extern function with naked attribute must not be silently dropped by merge_extern_decls.
.target "x86_64-unknown-linux-gnu"

.proc extern @f () : void, naked
.proc export @f () : void
entry:
    ret
.endproc
