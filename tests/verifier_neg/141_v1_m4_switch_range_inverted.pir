// EXPECT-ERR: switch range lower bound exceeds upper bound
target "aarch64-apple-darwin"

func @f(%x: i32) -> i32 {
.entry:
    switch.i32 %x, default .d [
        10..5 -> .a
    ]
.a:
    ret 1
.d:
    ret 0
}
