// MODE: HIR
// EXPECT_RET: 0
// Regression for B4:
//   Soft-float global legalization clears stale f32/f64 item_scalar on typed
//   bit-pattern globals and lowers f32/f64 items inside untyped braced globals.
target "aarch64-apple-darwin"

@g_f32_bits = global f32 = f32:0x3f800000, align 4
@g_f64_bits = global f64 = f64:0x4004000000000000, align 8
@g_untyped  = global align 8 { f32 1.5, f32:0x3f800000, f64 2.5, f64:0x4000000000000000 }

export func @main() -> i32 cc "c" nounwind {
.entry:
    %p1 = addr @g_f32_bits
    %v1 = load.i32 %p1, align 4
    %ok1 = cmp_eq.i32 %v1, 1065353216

    %p2 = addr @g_f64_bits
    %v2 = load.i64 %p2, align 8
    %ok2 = cmp_eq.i64 %v2, 4612811918334230528

    %pu = addr @g_untyped
    %u0 = load.i32 %pu, align 4
    %ok3 = cmp_eq.i32 %u0, 1069547520

    %pu1 = ptr_add.iptr %pu, 4 [inbounds]
    %u1 = load.i32 %pu1, align 4
    %ok4 = cmp_eq.i32 %u1, 1065353216

    %pu2 = ptr_add.iptr %pu, 8 [inbounds]
    %u2 = load.i64 %pu2, align 8
    %ok5 = cmp_eq.i64 %u2, 4612811918334230528

    %pu3 = ptr_add.iptr %pu, 16 [inbounds]
    %u3 = load.i64 %pu3, align 8
    %ok6 = cmp_eq.i64 %u3, 4611686018427387904

    %a1 = and.i8 %ok1, %ok2
    %a2 = and.i8 %a1, %ok3
    %a3 = and.i8 %a2, %ok4
    %a4 = and.i8 %a3, %ok5
    %a5 = and.i8 %a4, %ok6
    %z = zext.i32 %a5
    %ret = sub.i32 1, %z [wrap]
    ret %ret
}
