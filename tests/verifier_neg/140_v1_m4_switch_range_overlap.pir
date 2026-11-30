// EXPECT-ERR: overlapping or duplicate switch case range
target "aarch64-apple-darwin"

func @f(%x: i32) -> i32 {
.entry:
    switch.i32 %x, default .d [
        1..10 -> .a,
        5..15 -> .b
    ]
.a:
    ret 1
.b:
    ret 2
.d:
    ret 0
}
