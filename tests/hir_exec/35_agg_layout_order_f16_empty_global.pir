// MODE: HIR
// EXPECT_RET: 0
// Regression for LOW-7 (out-of-order layout global), LOW-8 (f16 agg int init),
// and LOW-16 (0-byte aggregate global with braced initializer).
target "aarch64-apple-darwin"

type @Rev    = layout(size 8, align 4) { @4: i32, @0: i32 }
type @RevGap = layout(size 12, align 4) { @8: i32, @0: i32 }
type @SF16   = { f16, f16 }
type @Empty  = {}

@g_rev   = global @Rev = { 100, 23 }, align 4
@g_gap   = global @RevGap = { 50, 7 }, align 4
@g_f16   = global @SF16 = { 1, -2 }, align 2
@g_empty = global @Empty = { zeroinit }, align 1

export func @main() -> i32 cc "c" nounwind {
.entry:
    // LOW-7: out-of-order layout global (no gap and with gap)
    %pr = addr @g_rev
    %pr0 = field_ptr @Rev, %pr, 0
    %pr1 = field_ptr @Rev, %pr, 1
    %vr0 = load.i32 %pr0, align 4
    %vr1 = load.i32 %pr1, align 4
    %ok1 = cmp_eq.i32 %vr0, 100
    %ok2 = cmp_eq.i32 %vr1, 23

    %pg = addr @g_gap
    %pg0 = field_ptr @RevGap, %pg, 0
    %pg1 = field_ptr @RevGap, %pg, 1
    %pg_mid = ptr_add.i64 %pg, 4 [inbounds]
    %vg0 = load.i32 %pg0, align 4
    %vg1 = load.i32 %pg1, align 4
    %vgm = load.i32 %pg_mid, align 4
    %ok3 = cmp_eq.i32 %vg0, 50
    %ok4 = cmp_eq.i32 %vg1, 7
    %ok5 = cmp_eq.i32 %vgm, 0

    // LOW-8: f16 struct field initialized with integer literals (1 -> 0x3C00=15360, -2 -> 0xC000=49152)
    %pf = addr @g_f16
    %pf0 = field_ptr @SF16, %pf, 0
    %pf1 = field_ptr @SF16, %pf, 1
    %vf0 = load.f16 %pf0, align 2
    %vf1 = load.f16 %pf1, align 2
    %bf0 = bitcast.i16 %vf0
    %bf1 = bitcast.i16 %vf1
    %ok6 = cmp_eq.i16 %bf0, 15360
    %ok7 = cmp_eq.i16 %bf1, 49152

    // LOW-16: 0-byte aggregate global with braced initializer
    %pe = addr @g_empty
    %ok8 = cmp_ne.ptr %pe, null

    %a1 = and.i8 %ok1, %ok2
    %a2 = and.i8 %ok3, %ok4
    %a3 = and.i8 %ok5, %ok6
    %a4 = and.i8 %ok7, %ok8
    %b1 = and.i8 %a1, %a2
    %b2 = and.i8 %a3, %a4
    %ok = and.i8 %b1, %b2
    %r  = select.i32 %ok, 0, 42
    ret %r
}
