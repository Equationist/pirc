target "s390x-unknown-linux-gnu"

export func @id_s32(%a: i32 signext, %b: i32 zeroext) -> i32 signext cc "c" nounwind {
.entry:
    %s = add.i32 %a, %b
    ret %s
}

export func @id_u32(%a: i32 zeroext) -> i32 zeroext cc "c" nounwind {
.entry:
    ret %a
}
