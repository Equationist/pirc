; MODE: HIR
; EXPECT_ERR: collides with emitted symbol 'foo'
; Regression: @foo and @raw"foo" emit identical linker symbols on non-prefixing targets (ELF/COFF/Wasm).
.target "x86_64-unknown-linux-gnu"

.data export @foo, i32, align 4
    .i32 1
.enddata

.data export @raw"foo", i32, align 4
    .i32 2
.enddata
