target "aarch64-apple-darwin"

func @pair() -> (i64, i64) {
.entry:
    ret 1, 2
}

export func @main() -> i32 cc "c" {
.entry:
    %only_one = call @pair()
    %r = trunc.i32 %only_one
    ret %r
}
