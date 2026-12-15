; MODE: HIR
; V1-M1: Alias targeting extern symbol is rejected.
.target "x86_64-unknown-linux-gnu"

.alias @bad_alias, @ext_fn

.proc extern @ext_fn () : void, cc "c"
