target "aarch64-apple-darwin"

func @f() -> i64 signext cc "c" {
.entry:
    ret 0
}
