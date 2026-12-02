// Regression: IEEE-754 round.f64 edge cases (0.5 - ulp, 2^52 + 1, -0.0, +/-0.5).
target "pic18-unknown-elf"

extern func @printf(%fmt: ptr, ...) -> i32 cc "c" nounwind
@fmt = data align 1 { "R=%lld,%lld,%lld,%lld\n", 0 }

func @main() -> i32 nounwind {
.entry:
    // 0.49999999999999994 -> +0.0
    %b1 = const.i64 0x3FDFFFFFFFFFFFFF
    %x1 = bitcast.f64 %b1
    %r1 = round.f64 %x1
    %o1 = bitcast.i64 %r1

    // 2^52 + 1 -> 2^52 + 1 (exact integer)
    %b2 = const.i64 0x4330000000000001
    %x2 = bitcast.f64 %b2
    %r2 = round.f64 %x2
    %o2 = bitcast.i64 %r2

    // -0.0 -> -0.0 (preserve sign bit)
    %b3 = const.i64 0x8000000000000000
    %x3 = bitcast.f64 %b3
    %r3 = round.f64 %x3
    %o3 = bitcast.i64 %r3

    // -0.5 -> -1.0 (ties away from zero)
    %b4 = const.i64 0xBFE0000000000000
    %x4 = bitcast.f64 %b4
    %r4 = round.f64 %x4
    %o4 = bitcast.i64 %r4

    %fp = addr @fmt
    %_ = call @printf(%fp, %o1, %o2, %o3, %o4)
    ret 0
}
