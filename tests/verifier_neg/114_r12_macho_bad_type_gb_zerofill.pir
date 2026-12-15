; R12: Mach-O section type gb_zerofill is rejected by LLVM-MC
.target "aarch64-apple-darwin"

.data export @g, i32, section "__DATA,__t,gb_zerofill"
    .zero
.enddata
