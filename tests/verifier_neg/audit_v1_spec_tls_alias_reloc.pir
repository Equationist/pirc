; MODE: HIR
; Alias to a .tls global cannot be used in a static .ptr initializer.
.target "x86_64-unknown-linux-gnu"

.tls @tvar, i32, align 4
    .i32 0
.enddata

.alias @tvar_alias, @tvar

.rodata @tab, align 8
    .ptr @tvar_alias
.enddata
