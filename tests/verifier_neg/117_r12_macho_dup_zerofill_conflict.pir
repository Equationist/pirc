; R12: Conflicting Mach-O zerofill vs non-zero regular in same (segment,section)
.target "aarch64-apple-darwin"

.data export @a, i32, section "__DATA,__dup,zerofill"
    .zero
.enddata
.data export @b, i32, section "__DATA,__dup,regular"
    .i32 1
.enddata
