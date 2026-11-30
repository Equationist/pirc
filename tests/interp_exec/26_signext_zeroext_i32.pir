// EXPECT_RET: 0
target "aarch64-apple-darwin"

export func @add_sext_zext(%a: i32 signext, %b: i32 zeroext) -> i32 signext cc "c" nounwind {
.entry:
    %r = add.i32 %a, %b
    ret %r
}

export func @ret_zext(%a: i32 zeroext) -> i32 zeroext cc "c" nounwind {
.entry:
    %r = xor.i32 %a, 0
    ret %r
}

export func @main() -> i32 cc "c" {
.entry:
    %v1 = call @add_sext_zext(-5, 12)
    %ok1 = cmp_eq.i32 %v1, 7
    br %ok1, .c2, .fail

.c2:
    %v2 = call @ret_zext(0x80000005)
    %ok2 = cmp_eq.i32 %v2, 0x80000005
    br %ok2, .pass, .fail

.pass:
    ret 0

.fail:
    ret 1
}
