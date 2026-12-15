; MODE: HIR
; V1-M1: Alias targeting undefined symbol is rejected.
.target "x86_64-unknown-linux-gnu"

.alias @bad_alias, @does_not_exist
