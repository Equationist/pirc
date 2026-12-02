target "x86_64-pc-windows-msvc"

// Regression test for B5:
// Win64 x86-64 AVX2 256-bit vectors (ymm6..ymm15) only preserve low 128 bits across calls.
// Values live across calls must be spilled rather than allocated to ymm6..ymm15.

func @clobber_ymm6(%k: i32) -> i32 cc "c" noinline nounwind {
.e:
    %b0 = splat.v8i32 %k
    %c1 = splat.v8i32 1
    %c2 = splat.v8i32 2
    %c3 = splat.v8i32 3
    %c4 = splat.v8i32 4
    %c5 = splat.v8i32 5
    %c6 = splat.v8i32 6
    %c7 = splat.v8i32 7
    %c8 = splat.v8i32 8
    %v0 = add.v8i32 %b0, %c1
    %v1 = add.v8i32 %b0, %c2
    %v2 = add.v8i32 %b0, %c3
    %v3 = add.v8i32 %b0, %c4
    %v4 = add.v8i32 %b0, %c5
    %v5 = add.v8i32 %b0, %c6
    %v6 = add.v8i32 %b0, %c7
    %v7 = add.v8i32 %b0, %c8
    %s0 = add.v8i32 %v0, %v1
    %s1 = add.v8i32 %v2, %v3
    %s2 = add.v8i32 %v4, %v5
    %s3 = add.v8i32 %v6, %v7
    %t0 = add.v8i32 %s0, %s1
    %t1 = add.v8i32 %s2, %s3
    %tot = add.v8i32 %t0, %t1
    %e = extract.v8i32 %tot, 7
    ret %e
}

func @caller_live_v256(%x: i32) -> i32 cc "c" noinline nounwind {
.e:
    %v0 = splat.v8i32 %x
    %v1 = insert.v8i32 %v0, 77, 6
    %v2 = insert.v8i32 %v1, 88, 7
    %ign = call @clobber_ymm6(3: i32)
    %e6 = extract.v8i32 %v2, 6
    %e7 = extract.v8i32 %v2, 7
    %s = add.i32 %e6, %e7
    %m = and.i32 %s, 127
    ret %m
}

export func @main() -> i32 {
.e:
    %r = call @caller_live_v256(5: i32)
    %ok = cmp_eq.i32 %r, 37
    %out = select.i32 %ok, 0, 1
    ret %out
}
