target "aarch64-apple-darwin"

func @bad() -> (i64, i64) cc "c" {
.entry:
    ret 1, 2
}
