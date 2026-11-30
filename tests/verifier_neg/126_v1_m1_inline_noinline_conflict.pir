// MODE: HIR
// V1-M1: Conflicting inline and noinline attributes are rejected.
target "x86_64-unknown-linux-gnu"
func @foo() -> void cc "internal" inline noinline {
.entry:
    ret
}
