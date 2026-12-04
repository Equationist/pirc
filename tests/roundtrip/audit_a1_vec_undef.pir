// Round-trip test for undef operands in vector extract/insert/shuffle and cast instructions.
target "x86_64-unknown-linux-gnu"

export func @vec_and_cast_undef(%v: v4i32) -> i64 {
.entry:
    %e = extract.v4i32 undef, 0
    %i = insert.v4i32 undef, %e, 1
    %s = shuffle.v4i32 undef, %i [0, 5, 2, 7]
    %s2 = shuffle.v4i32 %v, undef [0, 1, 2, 3]
    %sum = add.v4i32 %s, %s2 [wrap]
    %lane = extract.v4i32 %sum, 0
    %z = zext.i64 undef.i32
    %b = bitcast.i32 undef.f32
    %l64 = sext.i64 %lane
    %b64 = zext.i64 %b
    %r0 = add.i64 %z, %l64 [wrap]
    %r1 = add.i64 %r0, %b64 [wrap]
    ret %r1
}
