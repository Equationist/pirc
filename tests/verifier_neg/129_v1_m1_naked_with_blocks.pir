// MODE: HIR
// V1-M1: Naked function with basic blocks instead of raw asm is rejected.
target "x86_64-unknown-linux-gnu"
export func @bad_naked() -> void cc "c" naked {
.entry:
    ret
}
