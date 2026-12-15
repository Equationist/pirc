; R12: Mach-O 4th-field unknown section attribute must be rejected
.target "aarch64-apple-darwin"

.data export @g, i32, section "__DATA,__mysec,regular,bogus_attr"
    .i32 1
.enddata
