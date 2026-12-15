; R12: Mach-O segment name must start with an identifier character
.target "aarch64-apple-darwin"

.data export @g, i32, section "-bad,-sec"
    .i32 1
.enddata
