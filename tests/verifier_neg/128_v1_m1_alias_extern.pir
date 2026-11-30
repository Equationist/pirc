// MODE: HIR
// V1-M1: Alias targeting extern symbol is rejected.
target "x86_64-unknown-linux-gnu"
extern func @ext_fn() -> void cc "c"
@bad_alias = alias @ext_fn
